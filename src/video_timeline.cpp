#include "video_timeline.h"
#include "gpu_compositor.h"
#include "wgc_capture.h"
#include "gif_encoder.h"
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <cmath>
#include <cstring>
#include <emmintrin.h>

namespace yg {

namespace {

constexpr int64_t kMinDwellMs = 450;
constexpr int64_t kMaxDwellMs = 2600;
constexpr float kDwellMoveThreshold = 0.02f;
constexpr int64_t kZoomTransitionMs = 480;
constexpr int64_t kZoomConnectMaxGapMs = 900; // Recordly 同款相邻镜头直连平移最大间隔

inline float clamp01f(float v) {
    return std::clamp(v, 0.0f, 1.0f);
}

inline float easeOutZoomCurve(float t) {
    t = clamp01f(t);
    return 1.0f - std::pow(1.0f - t, 3.0f);
}

std::vector<TimeRange> mergeTimeRanges(std::vector<TimeRange> ranges, int64_t lo, int64_t hi) {
    std::vector<TimeRange> clean;
    for (auto r : ranges) {
        r.startMs = std::clamp(r.startMs, lo, hi);
        r.endMs = std::clamp(r.endMs, lo, hi);
        if (r.endMs - r.startMs >= 50) clean.push_back(r);
    }
    if (clean.empty()) return clean;
    std::sort(clean.begin(), clean.end(), [](const TimeRange& a, const TimeRange& b) {
        return a.startMs < b.startMs || (a.startMs == b.startMs && a.endMs < b.endMs);
    });
    std::vector<TimeRange> out;
    out.push_back(clean[0]);
    for (size_t i = 1; i < clean.size(); ++i) {
        if (clean[i].startMs <= out.back().endMs) {
            out.back().endMs = std::max(out.back().endMs, clean[i].endMs);
        } else {
            out.push_back(clean[i]);
        }
    }
    return out;
}

// 前置声明：定义在后方的匿名命名空间块内（同一翻译单元，同一匿名命名空间）
bool copyNv12SampleCompact(IMFSample* sample, int w, int h, std::vector<uint8_t>& out);
void nv12ToBgra601(const uint8_t* nv12, int bufW, int bufH, int outW, int outH, uint8_t* outBgra);

} // namespace

std::vector<TimelineSegment> buildTimelineSegments(const VideoEditProject& proj) {
    std::vector<TimelineSegment> segs;
    const int64_t totalMs = std::max<int64_t>(0, proj.sourceDurationMs);
    if (totalMs <= 0) return segs;

    int64_t t0 = std::clamp<int64_t>(proj.trimStartMs, 0, totalMs);
    int64_t t1 = (proj.trimEndMs > 0) ? std::clamp<int64_t>(proj.trimEndMs, t0, totalMs) : totalMs;
    if (t1 <= t0) return segs;

    // 1) 从 [t0, t1] 中扣除所有中间删减段 cutRanges，得到保留的源区间
    auto cuts = mergeTimeRanges(proj.cutRanges, t0, t1);
    std::vector<TimeRange> kept;
    int64_t cursor = t0;
    for (const auto& c : cuts) {
        if (c.startMs > cursor) {
            kept.push_back(TimeRange{ cursor, c.startMs });
        }
        cursor = std::max(cursor, c.endMs);
    }
    if (cursor < t1) {
        kept.push_back(TimeRange{ cursor, t1 });
    }
    if (kept.empty()) return segs;

    // 2) 在每个保留区间内按变速区域边界切分，生成最终有序片段
    int64_t outCursor = 0;
    for (const auto& kr : kept) {
        std::vector<int64_t> splitPts;
        splitPts.push_back(kr.startMs);
        splitPts.push_back(kr.endMs);
        for (const auto& sp : proj.speeds) {
            int64_t s0 = std::clamp(sp.startMs, kr.startMs, kr.endMs);
            int64_t s1 = std::clamp(sp.endMs, kr.startMs, kr.endMs);
            if (s1 > s0) {
                splitPts.push_back(s0);
                splitPts.push_back(s1);
            }
        }
        std::sort(splitPts.begin(), splitPts.end());
        splitPts.erase(std::unique(splitPts.begin(), splitPts.end()), splitPts.end());

        for (size_t i = 0; i + 1 < splitPts.size(); ++i) {
            int64_t a = splitPts[i];
            int64_t b = splitPts[i + 1];
            if (b <= a) continue;
            int64_t mid = a + (b - a) / 2;
            float spd = 1.0f;
            for (const auto& sp : proj.speeds) {
                if (mid >= sp.startMs && mid < sp.endMs) {
                    spd = std::clamp(sp.speed, 0.25f, 4.0f);
                }
            }
            int64_t outDur = std::max<int64_t>(1, static_cast<int64_t>(std::llround(static_cast<double>(b - a) / static_cast<double>(spd))));
            TimelineSegment seg;
            seg.srcStartMs = a;
            seg.srcEndMs = b;
            seg.outStartMs = outCursor;
            seg.outEndMs = outCursor + outDur;
            seg.speed = spd;
            segs.push_back(seg);
            outCursor += outDur;
        }
    }
    return segs;
}

int64_t computeOutputDurationMs(const std::vector<TimelineSegment>& segs) {
    return segs.empty() ? 0 : segs.back().outEndMs;
}

bool mapOutputMsToSourceMs(const std::vector<TimelineSegment>& segs, int64_t outMs,
                           int64_t& outSrcMs, float* outSpeed) {
    if (segs.empty()) return false;
    if (outMs <= segs.front().outStartMs) {
        outSrcMs = segs.front().srcStartMs;
        if (outSpeed) *outSpeed = segs.front().speed;
        return true;
    }
    if (outMs >= segs.back().outEndMs) {
        outSrcMs = segs.back().srcEndMs;
        if (outSpeed) *outSpeed = segs.back().speed;
        return true;
    }
    for (const auto& seg : segs) {
        if (outMs >= seg.outStartMs && outMs <= seg.outEndMs) {
            double frac = (seg.outEndMs > seg.outStartMs)
                ? static_cast<double>(outMs - seg.outStartMs) / static_cast<double>(seg.outEndMs - seg.outStartMs)
                : 0.0;
            outSrcMs = seg.srcStartMs + static_cast<int64_t>(std::llround(frac * static_cast<double>(seg.srcEndMs - seg.srcStartMs)));
            outSrcMs = std::clamp(outSrcMs, seg.srcStartMs, seg.srcEndMs);
            if (outSpeed) *outSpeed = seg.speed;
            return true;
        }
    }
    return false;
}

int64_t mapSourceMsToOutputMs(const std::vector<TimelineSegment>& segs, int64_t srcMs) {
    if (segs.empty()) return 0;
    for (const auto& seg : segs) {
        if (srcMs <= seg.srcStartMs) return seg.outStartMs;
        if (srcMs >= seg.srcStartMs && srcMs <= seg.srcEndMs) {
            double frac = (seg.srcEndMs > seg.srcStartMs)
                ? static_cast<double>(srcMs - seg.srcStartMs) / static_cast<double>(seg.srcEndMs - seg.srcStartMs)
                : 0.0;
            return seg.outStartMs + static_cast<int64_t>(std::llround(frac * static_cast<double>(seg.outEndMs - seg.outStartMs)));
        }
    }
    return segs.back().outEndMs;
}

float evaluateCubicBezierY(float normalizedX, float x1, float y1, float x2, float y2) {
    const double targetX = std::clamp(static_cast<double>(normalizedX), 0.0, 1.0);
    if (targetX <= 0.0 || targetX >= 1.0) return static_cast<float>(targetX);

    auto sampleX = [&](double t) {
        double inv = 1.0 - t;
        return 3.0 * inv * inv * t * x1 + 3.0 * inv * t * t * x2 + t * t * t;
    };
    auto sampleY = [&](double t) {
        double inv = 1.0 - t;
        return 3.0 * inv * inv * t * y1 + 3.0 * inv * t * t * y2 + t * t * t;
    };
    auto derivX = [&](double t) {
        double inv = 1.0 - t;
        return 3.0 * inv * inv * x1 + 6.0 * inv * t * (x2 - x1) + 3.0 * t * t * (1.0 - x2);
    };

    // 1:1 移植 FoxRec ZoomBezierCurve：先做 7 次牛顿法快速收敛，越界则退回 18 次二分精确求解
    double param = targetX;
    for (int i = 0; i < 7; ++i) {
        double err = sampleX(param) - targetX;
        if (std::fabs(err) < 1e-5) return static_cast<float>(sampleY(param));
        double d = derivX(param);
        if (std::fabs(d) < 1e-5) break;
        double next = param - err / d;
        if (next < 0.0 || next > 1.0) break;
        param = next;
    }

    double lo = 0.0, hi = 1.0;
    param = targetX;
    for (int i = 0; i < 18; ++i) {
        double x = sampleX(param);
        if (std::fabs(x - targetX) < 1e-5) return static_cast<float>(sampleY(param));
        if (x < targetX) lo = param;
        else hi = param;
        param = (lo + hi) * 0.5;
    }
    return static_cast<float>(sampleY(param));
}

float sampleZoomCurve(float progress, ZoomEasingMode mode) {
    progress = clamp01f(progress);
    if (progress <= 0.0f) return 0.0f;
    if (progress >= 1.0f) return 1.0f;
    switch (mode) {
    case ZoomEasingMode::Quintic:
        return evaluateCubicBezierY(progress, 0.82f, 0.0f, 0.18f, 1.0f);
    case ZoomEasingMode::Spring:
        return sampleZoomSpring(progress);
    case ZoomEasingMode::Cubic:
    default:
        return evaluateCubicBezierY(progress, 0.65f, 0.0f, 0.35f, 1.0f);
    }
}

float sampleZoomSpring(float progress, float targetDurationMs) {
    if (progress <= 0.0f) return 0.0f;
    if (progress >= 1.0f) return 1.0f;

    // 预采样 240Hz 临界阻尼弹簧曲线（复刻 Recordly zoomTransition.ts 思路）
    static const std::vector<float> kTable = []() {
        constexpr float kDtSec = 1.0f / 240.0f;
        constexpr float kTargetMs = 520.0f;
        constexpr float kStiffness = 220.0f;
        constexpr float kDamping = 28.0f;
        float pos = 0.0f;
        float vel = 0.0f;
        std::vector<float> samples;
        samples.reserve(256);
        samples.push_back(0.0f);
        for (int i = 1; i <= 480; ++i) {
            float tMs = static_cast<float>(i) * (1000.0f / 240.0f);
            float target = easeOutZoomCurve(tMs / kTargetMs);
            float acc = (target - pos) * kStiffness - vel * kDamping;
            vel += acc * kDtSec;
            pos += vel * kDtSec;
            samples.push_back(pos);
            if (tMs >= kTargetMs && pos >= 0.998f && std::fabs(vel) < 0.01f) break;
        }
        float norm = samples.back();
        if (norm > 1e-4f) {
            for (float& v : samples) v = clamp01f(v / norm);
        }
        samples.back() = 1.0f;
        return samples;
    }();
    (void)targetDurationMs;

    float fIdx = progress * static_cast<float>(kTable.size() - 1);
    size_t i0 = static_cast<size_t>(fIdx);
    size_t i1 = std::min(kTable.size() - 1, i0 + 1);
    float frac = fIdx - static_cast<float>(i0);
    return kTable[i0] + (kTable[i1] - kTable[i0]) * frac;
}

bool sampleSmoothedCursorAt(const VideoEditProject& proj, int64_t srcMs, float& outX, float& outY, float smooth01) {
    if (proj.cursorSamples.empty()) return false;
    const auto& smp = proj.cursorSamples;

    // 阻尼谐振弹簧（临界阻尼）闭式解沿时间轴因果递推，带速度项，跟手且无折线感；
    // 不再用高斯对称核（会用未来样本把当前位置"拽着走"，参考 Recordly 阻尼谐振弹簧）。
    // smooth01 由调用方传入「当前运镜自己」的值，多个运镜各自调参互不影响
    // （0%=极速贴手 10ms，50%=丝滑 47.5ms，100%=电影级稳重 160ms 时间常数）
    const float smooth = clamp01f(smooth01);
    const double tauMs = 10.0 + smooth * smooth * 150.0;
    const int64_t halfWin = static_cast<int64_t>(std::lround(tauMs * 5.0));

    // 二分查找因果窗口 [srcMs - halfWin, srcMs]（cursorSamples 录制时已按时间单调递增）
    auto itLo = std::lower_bound(smp.begin(), smp.end(), srcMs - halfWin,
        [](const CursorSample& a, int64_t t) { return a.timeMs < t; });
    auto itHi = std::upper_bound(smp.begin(), smp.end(), srcMs,
        [](int64_t t, const CursorSample& b) { return t < b.timeMs; });

    if (itLo == itHi) {
        // 窗口内无样本时取最近相邻样本线性插值
        auto itNext = std::lower_bound(smp.begin(), smp.end(), srcMs,
            [](const CursorSample& a, int64_t t) { return a.timeMs < t; });
        if (itNext == smp.begin()) {
            outX = smp.front().cx;
            outY = smp.front().cy;
        } else if (itNext == smp.end()) {
            outX = smp.back().cx;
            outY = smp.back().cy;
        } else {
            const auto& p0 = *(itNext - 1);
            const auto& p1 = *itNext;
            float t = (p1.timeMs > p0.timeMs)
                ? static_cast<float>(srcMs - p0.timeMs) / static_cast<float>(p1.timeMs - p0.timeMs)
                : 0.0f;
            outX = p0.cx + (p1.cx - p0.cx) * t;
            outY = p0.cy + (p1.cy - p0.cy) * t;
        }
        return true;
    }

    // e(t)=(e0+(v0+ωe0)t)e^{-ωt}, v(t)=(v0-ω(v0+ωe0)t)e^{-ωt}，每步仅一次 exp
    const double omega = 1.0 / tauMs;
    double px = itLo->cx, py = itLo->cy, vx = 0.0, vy = 0.0;
    for (auto it = itLo; it != itHi; ) {
        auto next = it + 1;
        const int64_t tEnd = (next != itHi) ? next->timeMs : srcMs;
        const double dt = static_cast<double>(tEnd - it->timeMs);
        if (dt > 0.0) {
            const double d = std::exp(-omega * dt);
            const double ex = px - it->cx, ey = py - it->cy;
            const double cx = vx + omega * ex, cy = vy + omega * ey;
            px = it->cx + (ex + cx * dt) * d;
            py = it->cy + (ey + cy * dt) * d;
            vx = (vx - omega * cx * dt) * d;
            vy = (vy - omega * cy * dt) * d;
        }
        it = next;
    }
    // sway：用弹簧末速度做小幅前瞻倾斜补偿（仅位置，不动色彩/像素路径）
    double sx = vx * tauMs * 0.15, sy = vy * tauMs * 0.15;
    if (sx > 0.02) sx = 0.02; else if (sx < -0.02) sx = -0.02;
    if (sy > 0.02) sy = 0.02; else if (sy < -0.02) sy = -0.02;
    outX = clamp01f(static_cast<float>(px + sx));
    outY = clamp01f(static_cast<float>(py + sy));
    return true;
}

// 每个运镜独立保存自己的运动模糊强度：取 srcMs 时刻"最近/正在生效"的那个运镜，
// 而不是全局一个值。多个运镜各自调参互不影响。
float zoomMotionBlurAt(const VideoEditProject& proj, int64_t srcMs) {
    if (proj.zooms.empty()) return clamp01f(proj.zoomMotionBlur);
    const ZoomRegion* best = nullptr;
    int64_t bestDist = INT64_MAX;
    for (const auto& z : proj.zooms) {
        int64_t dist = 0;
        if (srcMs < z.startMs) dist = z.startMs - srcMs;
        else if (srcMs > z.endMs) dist = srcMs - z.endMs;
        if (dist < bestDist) {
            bestDist = dist;
            best = &z;
        }
    }
    return clamp01f(best ? best->motionBlur : proj.zoomMotionBlur);
}

CameraViewRect evaluateZoomSelectionRectAt(const VideoEditProject& proj, const ZoomRegion& z, int64_t srcMs) {
    CropRectNorm crop = proj.crop;
    crop.clampValid();
    const float baseW = crop.right - crop.left;
    const float baseH = crop.bottom - crop.top;
    const float scale = std::clamp(z.scale, 1.05f, 4.0f);

    float fx = std::clamp(z.focusX, crop.left, crop.right);
    float fy = std::clamp(z.focusY, crop.top, crop.bottom);
    if (z.followCursor && sampleSmoothedCursorAt(proj, srcMs, fx, fy, z.followSmooth)) {
        fx = std::clamp(fx, crop.left, crop.right);
        fy = std::clamp(fy, crop.top, crop.bottom);
    }

    const float viewW = baseW / scale;
    const float viewH = baseH / scale;
    float vx0 = std::clamp(fx - viewW * 0.5f, crop.left, crop.right - viewW);
    float vy0 = std::clamp(fy - viewH * 0.5f, crop.top, crop.bottom - viewH);

    CameraViewRect out;
    out.scale = scale;
    out.srcLeft = vx0;
    out.srcTop = vy0;
    out.srcRight = vx0 + viewW;
    out.srcBottom = vy0 + viewH;
    return out;
}

bool computeNonOverlappingInsertRange(const std::vector<TimeRange>& existing,
                                      int64_t anchorMs, int64_t desiredDurMs, int64_t minDurMs,
                                      int64_t minLim, int64_t maxLim,
                                      int64_t& outStart, int64_t& outEnd) {
    if (maxLim - minLim < minDurMs) return false;
    anchorMs = std::clamp(anchorMs, minLim, maxLim);

    // 找出 anchorMs 左右两侧紧邻的已有区间边界，严格禁止重叠
    int64_t slotLo = minLim;
    int64_t slotHi = maxLim;
    for (const auto& r : existing) {
        if (r.endMs <= r.startMs) continue;
        if (anchorMs >= r.startMs && anchorMs <= r.endMs) {
            return false; // 播放头落在已有区间内，拒绝重叠添加
        }
        if (r.endMs <= anchorMs && r.endMs > slotLo) slotLo = r.endMs;
        if (r.startMs >= anchorMs && r.startMs < slotHi) slotHi = r.startMs;
    }

    if (slotHi - slotLo < minDurMs) return false;
    int64_t s = anchorMs;
    int64_t e = std::min(slotHi, s + desiredDurMs);
    if (e - s < minDurMs) {
        e = slotHi;
        s = std::max(slotLo, e - desiredDurMs);
    }
    if (e - s < minDurMs) return false;
    outStart = s;
    outEnd = e;
    return true;
}

CameraViewRect evaluateCameraAtSourceMs(const VideoEditProject& proj, int64_t srcMs) {
    CropRectNorm crop = proj.crop;
    crop.clampValid();
    const float baseW = crop.right - crop.left;
    const float baseH = crop.bottom - crop.top;

    CameraViewRect out;
    out.scale = 1.0f;
    out.srcLeft = crop.left;
    out.srcTop = crop.top;
    out.srcRight = crop.right;
    out.srcBottom = crop.bottom;

    if (proj.zooms.empty()) return out;

    // 热路径零分配优化：若 proj.zooms 已全部有效且按 startMs 有序，直接原地只读遍历，0 次 vector 分配与 sort！
    bool fastSorted = true;
    int64_t prevStart = INT64_MIN;
    for (const auto& z : proj.zooms) {
        if (z.endMs <= z.startMs || z.scale <= 1.01f || z.startMs < prevStart) {
            fastSorted = false;
            break;
        }
        prevStart = z.startMs;
    }

    std::vector<ZoomRegion> fallbackSorted;
    const ZoomRegion* zData = proj.zooms.data();
    size_t zCount = proj.zooms.size();
    if (!fastSorted) {
        fallbackSorted.reserve(proj.zooms.size());
        for (const auto& z : proj.zooms) {
            if (z.endMs > z.startMs && z.scale > 1.01f) fallbackSorted.push_back(z);
        }
        if (fallbackSorted.empty()) return out;
        std::sort(fallbackSorted.begin(), fallbackSorted.end(), [](const ZoomRegion& a, const ZoomRegion& b) {
            return a.startMs < b.startMs;
        });
        zData = fallbackSorted.data();
        zCount = fallbackSorted.size();
    }

    auto resolveFocus = [&](const ZoomRegion& z, int64_t tMs, float& fx, float& fy) {
        if (z.followCursor && sampleSmoothedCursorAt(proj, tMs, fx, fy, z.followSmooth)) {
            fx = std::clamp(fx, crop.left, crop.right);
            fy = std::clamp(fy, crop.top, crop.bottom);
        } else {
            fx = std::clamp(z.focusX, crop.left, crop.right);
            fy = std::clamp(z.focusY, crop.top, crop.bottom);
        }
    };

    float bestScale = 1.0f;
    float focusX = crop.left + baseW * 0.5f;
    float focusY = crop.top + baseH * 0.5f;

    // 1) 平滑衔接（相邻缩放块间隔 > 0 且 <= kZoomConnectMaxGapMs 时，直接在两块之间的黑色空档内直连平移过渡，
    //    既不再先缩回 1.0x，也不侵占前/后效果轴内部的满倍率区间）
    if (proj.zoomSmoothConnect) {
        for (size_t i = 0; i + 1 < zCount; ++i) {
            const auto& a = zData[i];
            const auto& b = zData[i + 1];
            const int64_t gap = b.startMs - a.endMs;
            if (gap <= 0 || gap > kZoomConnectMaxGapMs) continue;

            if (srcMs > a.endMs && srcMs < b.startMs) {
                float p = static_cast<float>(srcMs - a.endMs) / static_cast<float>(gap);
                float sp = sampleZoomCurve(p, b.easing); // blend 终点是 b，用 b 自己的缓动曲线收尾
                float ax = 0.5f, ay = 0.5f, bx = 0.5f, by = 0.5f;
                resolveFocus(a, srcMs, ax, ay);
                resolveFocus(b, srcMs, bx, by);
                bestScale = std::clamp(a.scale, 1.0f, 4.0f) + (std::clamp(b.scale, 1.0f, 4.0f) - std::clamp(a.scale, 1.0f, 4.0f)) * sp;
                focusX = ax + (bx - ax) * sp;
                focusY = ay + (by - ay) * sp;
                goto apply_camera;
            }
        }
    }

    // 2) 常规单块缩放计算：
    //    - 效果轴内部 [z.startMs, z.endMs] 全程保持 100% 满倍率放大
    //    - 放大过渡在左外侧黑色空档 [z.startMs - transIn, z.startMs) 完成
    //    - 缩小过渡在右外侧黑色空档 (z.endMs, z.endMs + transOut] 完成
    for (size_t i = 0; i < zCount; ++i) {
        const auto& z = zData[i];
        const bool connectedPrev = proj.zoomSmoothConnect && i > 0 &&
                                   (z.startMs - zData[i - 1].endMs >= -200) &&
                                   (z.startMs - zData[i - 1].endMs <= kZoomConnectMaxGapMs);
        const bool connectedNext = proj.zoomSmoothConnect && (i + 1 < zCount) &&
                                   (zData[i + 1].startMs - z.endMs >= -200) &&
                                   (zData[i + 1].startMs - z.endMs <= kZoomConnectMaxGapMs);

        int64_t transIn = 0;
        if (!connectedPrev) {
            const int64_t leftSpace = (i > 0)
                ? std::max<int64_t>(0, (z.startMs - zData[i - 1].endMs) / 2)
                : std::max<int64_t>(0, z.startMs);
            transIn = std::min<int64_t>(kZoomTransitionMs, leftSpace);
        }

        int64_t transOut = 0;
        if (!connectedNext) {
            int64_t rightSpace = kZoomTransitionMs;
            if (i + 1 < zCount) {
                rightSpace = std::max<int64_t>(0, (zData[i + 1].startMs - z.endMs) / 2);
            } else if (proj.sourceDurationMs > 0) {
                rightSpace = std::max<int64_t>(0, proj.sourceDurationMs - z.endMs);
            }
            transOut = std::min<int64_t>(kZoomTransitionMs, rightSpace);
        }

        float strength = 0.0f;
        if (srcMs >= z.startMs && srcMs <= z.endMs) {
            strength = 1.0f;
        } else if (transIn > 0 && srcMs >= z.startMs - transIn && srcMs < z.startMs) {
            float p = static_cast<float>(srcMs - (z.startMs - transIn)) / static_cast<float>(transIn);
            strength = sampleZoomCurve(p, z.easing);
        } else if (transOut > 0 && srcMs > z.endMs && srcMs <= z.endMs + transOut) {
            float p = static_cast<float>((z.endMs + transOut) - srcMs) / static_cast<float>(transOut);
            strength = sampleZoomCurve(p, z.easing);
        } else {
            continue;
        }

        float curScale = 1.0f + (std::clamp(z.scale, 1.0f, 4.0f) - 1.0f) * strength;
        if (curScale > bestScale) {
            bestScale = curScale;
            resolveFocus(z, srcMs, focusX, focusY);
        }
    }

apply_camera:
    if (bestScale <= 1.001f) {
        return out;
    }

    // 在 Crop 裁剪框内缩放并严格夹紧边界，保证绝不露出裁剪框外黑边
    const float viewW = baseW / bestScale;
    const float viewH = baseH / bestScale;
    float vx0 = focusX - viewW * 0.5f;
    float vy0 = focusY - viewH * 0.5f;
    vx0 = std::clamp(vx0, crop.left, crop.right - viewW);
    vy0 = std::clamp(vy0, crop.top, crop.bottom - viewH);

    out.scale = bestScale;
    out.srcLeft = vx0;
    out.srcTop = vy0;
    out.srcRight = vx0 + viewW;
    out.srcBottom = vy0 + viewH;
    return out;
}

bool isProjectUnmodifiedForFastCopy(const VideoEditProject& proj, int recResolutionMode) {
    if (proj.exportAsGif) return false;
    if (proj.trimStartMs > 20 || proj.trimEndMs < proj.sourceDurationMs - 20) return false;
    if (!proj.cutRanges.empty() || !proj.zooms.empty() || !proj.speeds.empty()) return false;
    if (!proj.crop.isFull()) return false;
    if (proj.camOverlay.enabled && !proj.camMp4Path.empty()) return false;
    if (proj.showKeyOsd && !proj.keyEvents.empty()) return false;
    if (proj.showClickRipples) {
        for (const auto& s : proj.cursorSamples) {
            if (s.eventType != CursorEventType::Move) return false;
        }
    }
    int maxH = 0;
    if (recResolutionMode == 1) maxH = 1080;
    else if (recResolutionMode == 2) maxH = 720;
    if (maxH > 0 && proj.sourceHeight > maxH) return false;
    return true;
}

std::vector<ZoomRegion> buildZoomRegionsFromMarks(const VideoEditProject& proj, const std::vector<ZoomMarkEvent>& marks) {
    std::vector<ZoomRegion> out;
    if (marks.empty() || proj.sourceDurationMs <= 400) return out;
    auto sorted = marks;
    std::sort(sorted.begin(), sorted.end(), [](const ZoomMarkEvent& a, const ZoomMarkEvent& b) {
        return a.timeMs < b.timeMs;
    });
    std::vector<TimeRange> occupied;
    occupied.reserve(sorted.size());
    for (const auto& m : sorted) {
        int64_t anchor = std::clamp<int64_t>(m.timeMs - 300, 0, proj.sourceDurationMs);
        int64_t s = 0, e = 0;
        if (!computeNonOverlappingInsertRange(occupied, anchor, 2200, 400, 0, proj.sourceDurationMs, s, e)) {
            continue;
        }
        ZoomRegion z;
        z.startMs = s;
        z.endMs = e;
        z.scale = 1.8f;
        z.focusX = std::clamp(m.cx, 0.0f, 1.0f);
        z.focusY = std::clamp(m.cy, 0.0f, 1.0f);
        z.isSuggestion = false;
        z.followCursor = !proj.cursorSamples.empty();
        z.motionBlur = clamp01f(proj.zoomMotionBlur); // 录中打点生成的运镜先用项目默认模糊，之后可单独调
        z.easing = proj.zoomEasing;                   // 缓动曲线 / 跟随平滑同样沿用项目默认，之后各自独立
        z.followSmooth = proj.zoomFollowSmooth;
        out.push_back(z);
        occupied.push_back({ s, e });
    }
    return out;
}

std::vector<ZoomRegion> generateAutoZoomSuggestions(const VideoEditProject& proj) {
    std::vector<ZoomRegion> result;
    if (proj.cursorSamples.empty() || proj.sourceDurationMs <= 600) return result;

    // 1) 过滤并按时间排序
    std::vector<CursorSample> samples = proj.cursorSamples;
    std::sort(samples.begin(), samples.end(), [](const CursorSample& a, const CursorSample& b) {
        return a.timeMs < b.timeMs;
    });

    struct Cluster {
        int64_t startMs = 0;
        int64_t endMs = 0;
        float sumX = 0.0f;
        float sumY = 0.0f;
        int count = 0;
        int priority = 0; // 2=点击簇, 1=停留簇
    };
    std::vector<Cluster> clusters;

    // 2) 显式点击聚类：仅当时间间隔 <= 1100ms 且 两次点击位置距离 < 15%（如原地双击/连点同一目标）才合并为同一簇；
    // 移到新位置点击时自动拆分为独立运镜块，绝不把整段视频糊成一个大块！
    constexpr int64_t kLocalClickMergeMs = 1100;
    constexpr float kLocalClickRadius = 0.15f;
    for (const auto& s : samples) {
        if (s.eventType == CursorEventType::Move) continue;
        bool canMerge = false;
        if (!clusters.empty() && clusters.back().priority == 2) {
            const auto& prev = clusters.back();
            float avgX = prev.sumX / static_cast<float>(std::max(1, prev.count));
            float avgY = prev.sumY / static_cast<float>(std::max(1, prev.count));
            if (s.timeMs - prev.endMs <= kLocalClickMergeMs &&
                std::hypot(s.cx - avgX, s.cy - avgY) <= kLocalClickRadius) {
                canMerge = true;
            }
        }
        if (canMerge) {
            auto& c = clusters.back();
            c.endMs = s.timeMs;
            c.sumX += s.cx;
            c.sumY += s.cy;
            ++c.count;
        } else {
            Cluster c;
            c.startMs = s.timeMs;
            c.endMs = s.timeMs;
            c.sumX = s.cx;
            c.sumY = s.cy;
            c.count = 1;
            c.priority = 2;
            clusters.push_back(c);
        }
    }

    // 3) 仅在远离现有点击簇（间隔 > 1800ms）的空档检测光标静止停留簇
    if (samples.size() >= 2) {
        size_t runStart = 0;
        auto pushDwell = [&](size_t sIdx, size_t eIdx) {
            if (eIdx - sIdx < 2) return;
            int64_t dur = samples[eIdx - 1].timeMs - samples[sIdx].timeMs;
            if (dur < kMinDwellMs || dur > kMaxDwellMs) return;
            float sx = 0.0f, sy = 0.0f;
            for (size_t i = sIdx; i < eIdx; ++i) {
                sx += samples[i].cx;
                sy += samples[i].cy;
            }
            Cluster c;
            c.startMs = samples[sIdx].timeMs;
            c.endMs = samples[eIdx - 1].timeMs;
            c.sumX = sx;
            c.sumY = sy;
            c.count = static_cast<int>(eIdx - sIdx);
            c.priority = 1;
            // 若与现有点击簇时间相近（1.8 秒内），不重复添加
            for (const auto& ex : clusters) {
                if (c.startMs <= ex.endMs + 1800 && c.endMs >= ex.startMs - 1800) return;
            }
            clusters.push_back(c);
        };

        for (size_t i = 1; i < samples.size(); ++i) {
            float dx = samples[i].cx - samples[runStart].cx;
            float dy = samples[i].cy - samples[runStart].cy;
            if (std::hypot(dx, dy) > kDwellMoveThreshold) {
                pushDwell(runStart, i);
                runStart = i;
            }
        }
        pushDwell(runStart, samples.size());
    }

    if (clusters.empty()) return result;

    std::sort(clusters.begin(), clusters.end(), [](const Cluster& a, const Cluster& b) {
        return a.startMs < b.startMs;
    });

    const int64_t trimLo = std::clamp<int64_t>(proj.trimStartMs, 0, proj.sourceDurationMs);
    const int64_t trimHi = (proj.trimEndMs > 0) ? std::clamp<int64_t>(proj.trimEndMs, trimLo, proj.sourceDurationMs) : proj.sourceDurationMs;

    // 按簇逐一生成精准的独立运镜区间（前导 260ms + 聚焦停留 850ms，总长约 1.2~1.8s，不吞并相邻操作）
    for (size_t idx = 0; idx < clusters.size(); ++idx) {
        const auto& c = clusters[idx];
        int64_t zs = std::max(trimLo, c.startMs - 260);
        int64_t ze = std::min(trimHi, std::max(c.endMs + 850, zs + 1200));
        // 若与下一个点击簇挨得较近，按两簇中点优雅切分并留 80ms 呼吸空隙，保证两次操作分成 2 个清晰运镜块
        if (idx + 1 < clusters.size()) {
            int64_t nextStart = clusters[idx + 1].startMs;
            if (ze > nextStart - 220) {
                int64_t mid = (c.endMs + nextStart) / 2;
                ze = std::min(ze, std::max(zs + 550, mid - 40));
            }
        }
        if (!result.empty() && zs < result.back().endMs + 60) {
            zs = result.back().endMs + 60;
        }
        if (ze - zs < 500) continue;

        bool hitsExisting = false;
        for (const auto& ex : proj.zooms) {
            if (zs < ex.endMs + 60 && ze > ex.startMs - 60) { hitsExisting = true; break; }
        }
        if (hitsExisting) continue;

        ZoomRegion z;
        z.startMs = zs;
        z.endMs = ze;
        z.scale = (c.priority >= 2) ? 1.8f : 1.6f;
        z.focusX = clamp01f(c.sumX / static_cast<float>(std::max(1, c.count)));
        z.focusY = clamp01f(c.sumY / static_cast<float>(std::max(1, c.count)));
        z.isSuggestion = true;
        z.followCursor = true;
        z.motionBlur = clamp01f(proj.zoomMotionBlur);
        z.easing = proj.zoomEasing;
        z.followSmooth = proj.zoomFollowSmooth;
        result.push_back(z);
        if (result.size() >= 12) break;
    }

    return result;
}

std::vector<float> timeStretchStereoPcm(const float* inInterleaved, size_t inFrames,
                                        int sampleRate, float speed) {
    if (!inInterleaved || inFrames == 0 || sampleRate <= 0) return {};
    speed = std::clamp(speed, 0.25f, 4.0f);
    if (std::fabs(speed - 1.0f) < 0.01f) {
        return std::vector<float>(inInterleaved, inInterleaved + inFrames * 2);
    }

    const size_t outFrames = std::max<size_t>(1, static_cast<size_t>(std::llround(static_cast<double>(inFrames) / static_cast<double>(speed))));
    std::vector<float> out(outFrames * 2, 0.0f);
    std::vector<float> weight(outFrames, 0.0f);

    // 轻量化 Hann 窗 Overlap-Add（WSOLA 互相关相位微调）实现保音调自然变速
    const size_t winLen = std::clamp<size_t>(static_cast<size_t>(sampleRate / 25), 256, 2048); // ~40ms 窗
    const size_t hopOut = winLen / 2;
    const int searchRad = static_cast<int>(winLen / 8);

    std::vector<float> hann(winLen);
    constexpr double kTwoPi = 6.28318530717958647692;
    for (size_t i = 0; i < winLen; ++i) {
        hann[i] = static_cast<float>(0.5 * (1.0 - std::cos(kTwoPi * static_cast<double>(i) / static_cast<double>(winLen - 1))));
    }

    size_t prevSrcPos = 0;
    bool hasPrev = false;

    for (size_t outPos = 0; outPos < outFrames; outPos += hopOut) {
        int64_t idealIn = static_cast<int64_t>(std::llround(static_cast<double>(outPos) * static_cast<double>(speed)));
        int64_t chosenIn = std::clamp<int64_t>(idealIn, 0, static_cast<int64_t>(inFrames) - 1);

        // 在理想源位置附近小窗口内寻找与上一帧重叠区波形相位最契合的起点，消除咔嗒声
        if (hasPrev && inFrames > winLen && outPos >= hopOut) {
            size_t refStart = std::min(inFrames - 1, prevSrcPos + hopOut);
            size_t cmpLen = std::min<size_t>(hopOut / 2, (inFrames > refStart) ? (inFrames - refStart) : 0);
            if (cmpLen >= 32) {
                int64_t lo = std::max<int64_t>(0, idealIn - searchRad);
                int64_t hi = std::min<int64_t>(static_cast<int64_t>(inFrames - cmpLen), idealIn + searchRad);
                float bestCorr = -1e30f;
                for (int64_t cand = lo; cand <= hi; cand += 4) {
                    float corr = 0.0f;
                    for (size_t k = 0; k < cmpLen; k += 2) {
                        corr += inInterleaved[(refStart + k) * 2] * inInterleaved[(static_cast<size_t>(cand) + k) * 2];
                    }
                    if (corr > bestCorr) {
                        bestCorr = corr;
                        chosenIn = cand;
                    }
                }
            }
        }

        const size_t srcBase = static_cast<size_t>(chosenIn);
        const size_t nCopy = std::min({ winLen, inFrames - srcBase, outFrames - outPos });
        for (size_t k = 0; k < nCopy; ++k) {
            float w = hann[k];
            out[(outPos + k) * 2 + 0] += inInterleaved[(srcBase + k) * 2 + 0] * w;
            out[(outPos + k) * 2 + 1] += inInterleaved[(srcBase + k) * 2 + 1] * w;
            weight[outPos + k] += w;
        }
        prevSrcPos = srcBase;
        hasPrev = true;
    }

    for (size_t i = 0; i < outFrames; ++i) {
        if (weight[i] > 1e-4f) {
            float inv = 1.0f / weight[i];
            out[i * 2 + 0] = std::clamp(out[i * 2 + 0] * inv, -1.0f, 1.0f);
            out[i * 2 + 1] = std::clamp(out[i * 2 + 1] * inv, -1.0f, 1.0f);
        }
    }
    return out;
}

void renderCroppedZoomedFrameBgra(const uint8_t* srcBgra, int srcW, int srcH,
                                  const CameraViewRect& cam,
                                  uint8_t* dstBgra, int dstW, int dstH) {
    if (!srcBgra || !dstBgra || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return;

    const float sx0 = std::clamp(cam.srcLeft, 0.0f, 1.0f) * static_cast<float>(srcW);
    const float sy0 = std::clamp(cam.srcTop, 0.0f, 1.0f) * static_cast<float>(srcH);
    const float sw = std::max(1.0f, (std::clamp(cam.srcRight, 0.0f, 1.0f) - std::clamp(cam.srcLeft, 0.0f, 1.0f)) * static_cast<float>(srcW));
    const float sh = std::max(1.0f, (std::clamp(cam.srcBottom, 0.0f, 1.0f) - std::clamp(cam.srcTop, 0.0f, 1.0f)) * static_cast<float>(srcH));

    // 1:1 精确无缩放快路径
    if (std::fabs(sw - static_cast<float>(dstW)) < 0.5f &&
        std::fabs(sh - static_cast<float>(dstH)) < 0.5f) {
        int ix0 = std::clamp(static_cast<int>(std::lround(sx0)), 0, std::max(0, srcW - dstW));
        int iy0 = std::clamp(static_cast<int>(std::lround(sy0)), 0, std::max(0, srcH - dstH));
        for (int y = 0; y < dstH; ++y) {
            std::memcpy(dstBgra + static_cast<size_t>(y) * dstW * 4,
                        srcBgra + (static_cast<size_t>(iy0 + y) * srcW + ix0) * 4,
                        static_cast<size_t>(dstW) * 4);
        }
        return;
    }

    // 预计算 X 轴双线性定点插值索引与权重（thread_local 复用缓冲，消除热路径每帧 3 次堆分配）
    thread_local std::vector<int> x0Arr;
    thread_local std::vector<int> x1Arr;
    thread_local std::vector<uint32_t> wxArr;
    x0Arr.resize(static_cast<size_t>(dstW));
    x1Arr.resize(static_cast<size_t>(dstW));
    wxArr.resize(static_cast<size_t>(dstW));
    const float scaleX = sw / static_cast<float>(dstW);
    const float scaleY = sh / static_cast<float>(dstH);
    for (int x = 0; x < dstW; ++x) {
        float fx = sx0 + (static_cast<float>(x) + 0.5f) * scaleX - 0.5f;
        fx = std::clamp(fx, 0.0f, static_cast<float>(srcW - 1));
        int ix = static_cast<int>(fx);
        int ix1 = std::min(srcW - 1, ix + 1);
        x0Arr[static_cast<size_t>(x)] = ix * 4;
        x1Arr[static_cast<size_t>(x)] = ix1 * 4;
        wxArr[static_cast<size_t>(x)] = static_cast<uint32_t>((fx - static_cast<float>(ix)) * 256.0f);
    }

    const size_t srcStride = static_cast<size_t>(srcW) * 4;
    const size_t dstStride = static_cast<size_t>(dstW) * 4;
    for (int y = 0; y < dstH; ++y) {
        float fy = sy0 + (static_cast<float>(y) + 0.5f) * scaleY - 0.5f;
        fy = std::clamp(fy, 0.0f, static_cast<float>(srcH - 1));
        int iy = static_cast<int>(fy);
        int iy1 = std::min(srcH - 1, iy + 1);
        uint32_t wy = static_cast<uint32_t>((fy - static_cast<float>(iy)) * 256.0f);
        uint32_t iwy = 256u - wy;

        const uint8_t* r0 = srcBgra + static_cast<size_t>(iy) * srcStride;
        const uint8_t* r1 = srcBgra + static_cast<size_t>(iy1) * srcStride;
        uint8_t* dp = dstBgra + static_cast<size_t>(y) * dstStride;

        for (int x = 0; x < dstW; ++x) {
            const int ox0 = x0Arr[static_cast<size_t>(x)];
            const int ox1 = x1Arr[static_cast<size_t>(x)];
            const uint32_t wx = wxArr[static_cast<size_t>(x)];
            const uint32_t iwx = 256u - wx;

            const uint32_t w00 = iwx * iwy;
            const uint32_t w10 = wx * iwy;
            const uint32_t w01 = iwx * wy;
            const uint32_t w11 = wx * wy;

            const uint8_t* p00 = r0 + ox0;
            const uint8_t* p10 = r0 + ox1;
            const uint8_t* p01 = r1 + ox0;
            const uint8_t* p11 = r1 + ox1;

            uint8_t* outP = dp + static_cast<size_t>(x) * 4;
            outP[0] = static_cast<uint8_t>((p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768u) >> 16);
            outP[1] = static_cast<uint8_t>((p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768u) >> 16);
            outP[2] = static_cast<uint8_t>((p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768u) >> 16);
            outP[3] = 255;
        }
    }
}

void renderProjectFrameBgra(const VideoEditProject& proj, const uint8_t* srcBgra, int srcW, int srcH,
                            int64_t srcMs, uint8_t* dstBgra, int dstW, int dstH) {
    if (!srcBgra || !dstBgra || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0) return;

    const CameraViewRect cam = evaluateCameraAtSourceMs(proj, srcMs);
    renderCroppedZoomedFrameBgra(srcBgra, srcW, srcH, cam, dstBgra, dstW, dstH);

    // Recordly 风格定向运动模糊：仅当开启运动模糊且镜头正在明显平移/推拉时生效（静止帧零额外开销）
    const float blurAmt = zoomMotionBlurAt(proj, srcMs);
    if (blurAmt <= 0.01f || proj.zooms.empty()) return;

    const CameraViewRect prevCam = evaluateCameraAtSourceMs(proj, std::max<int64_t>(0, srcMs - 20));
    const float curCx = (cam.srcLeft + cam.srcRight) * 0.5f;
    const float curCy = (cam.srcTop + cam.srcBottom) * 0.5f;
    const float prevCx = (prevCam.srcLeft + prevCam.srcRight) * 0.5f;
    const float prevCy = (prevCam.srcTop + prevCam.srcBottom) * 0.5f;
    const float viewW = std::max(0.05f, cam.srcRight - cam.srcLeft);
    const float viewH = std::max(0.05f, cam.srcBottom - cam.srcTop);

    float dxPx = ((curCx - prevCx) / viewW) * static_cast<float>(dstW) * blurAmt * 1.4f;
    float dyPx = ((curCy - prevCy) / viewH) * static_cast<float>(dstH) * blurAmt * 1.4f;
    const float dScale = std::fabs(cam.scale - prevCam.scale) * blurAmt * 14.0f;
    float mag = std::hypot(dxPx, dyPx);
    if (mag < 1.2f && dScale < 0.8f) return;

    // 限制单帧最大拖影半径防止过度糊化
    if (mag > 22.0f) {
        float sc = 22.0f / mag;
        dxPx *= sc;
        dyPx *= sc;
        mag = 22.0f;
    }

    std::vector<uint8_t> snap(dstBgra, dstBgra + static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4);
    const int taps = (mag > 8.0f || dScale > 4.0f) ? 7 : 5;
    const int half = taps / 2;
    const float halfF = static_cast<float>(half);
    const size_t stride = static_cast<size_t>(dstW) * 4;
    const float radialK = std::clamp(dScale * 0.012f, 0.0f, 0.08f);
    const float cxF = static_cast<float>(dstW) * 0.5f;
    const float cyF = static_cast<float>(dstH) * 0.5f;

    for (int y = 0; y < dstH; ++y) {
        uint8_t* dp = dstBgra + static_cast<size_t>(y) * stride;
        const float rdy = (static_cast<float>(y) - cyF) * radialK;
        for (int x = 0; x < dstW; ++x) {
            const float rdx = (static_cast<float>(x) - cxF) * radialK;
            const float vx = dxPx + rdx;
            const float vy = dyPx + rdy;
            int sumB = 0, sumG = 0, sumR = 0;
            for (int t = -half; t <= half; ++t) {
                float f = static_cast<float>(t) / halfF;
                int sx = std::clamp(static_cast<int>(std::lround(static_cast<float>(x) + vx * f)), 0, dstW - 1);
                int sy = std::clamp(static_cast<int>(std::lround(static_cast<float>(y) + vy * f)), 0, dstH - 1);
                const uint8_t* sp = snap.data() + static_cast<size_t>(sy) * stride + static_cast<size_t>(sx) * 4;
                sumB += sp[0];
                sumG += sp[1];
                sumR += sp[2];
            }
            uint8_t* op = dp + static_cast<size_t>(x) * 4;
            op[0] = static_cast<uint8_t>(sumB / taps);
            op[1] = static_cast<uint8_t>(sumG / taps);
            op[2] = static_cast<uint8_t>(sumR / taps);
            op[3] = 255;
        }
    }
}

bool copyMfRgb32SampleToBgra(IMFSample* sample, int visW, int visH, int bufH,
                             LONG defaultStride, std::vector<uint8_t>& outBgra) {
    if (!sample || visW <= 0 || visH <= 0) return false;
    if (bufH < visH) bufH = visH;

    // 关键：优先 GetBufferByIndex(0) 保留原始 IMF2DBuffer 2D 步长元数据，严禁盲目先调 ConvertToContiguousBuffer 丢掉真实 pitch！
    DWORD bufCount = 0;
    ComPtr<IMFMediaBuffer> buf;
    if (SUCCEEDED(sample->GetBufferCount(&bufCount)) && bufCount == 1) {
        sample->GetBufferByIndex(0, buf.GetAddressOf());
    }
    if (!buf) {
        if (FAILED(sample->ConvertToContiguousBuffer(buf.GetAddressOf())) || !buf) return false;
    }

    const size_t visRowBytes = static_cast<size_t>(visW) * 4;
    const size_t totalBytes = visRowBytes * static_cast<size_t>(visH);
    outBgra.resize(totalBytes);

    bool copied = false;
    ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(buf.As(&buf2d)) && buf2d) {
        BYTE* scan0 = nullptr;
        LONG pitch = 0;
        if (SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
            if (scan0 && std::abs(pitch) >= static_cast<LONG>(visRowBytes)) {
                for (int y = 0; y < visH; ++y) {
                    const BYTE* srcRow = scan0 + static_cast<ptrdiff_t>(y) * static_cast<ptrdiff_t>(pitch);
                    std::memcpy(outBgra.data() + static_cast<size_t>(y) * visRowBytes, srcRow, visRowBytes);
                }
                copied = true;
            }
            // 严格配对 Unlock2D：无论 pitch 是否满足条件，只要 Lock2D 成功都必须解锁，绝不阻塞后续 buf->Lock
            buf2d->Unlock2D();
        }
    }

    if (!copied) {
        BYTE* p = nullptr;
        DWORD maxL = 0, curL = 0;
        if (SUCCEEDED(buf->Lock(&p, &maxL, &curL)) && p) {
            LONG stride = (defaultStride != 0) ? defaultStride : static_cast<LONG>(visRowBytes);
            size_t absStride = static_cast<size_t>(std::abs(stride));
            // 二次自校验：若实际缓冲字节数是 bufH 的精确整数倍且大于等于预期步长，自动校正为真实对齐步长（根治非 16px 宽度歪斜）
            if (bufH > 0 && curL >= visRowBytes * static_cast<size_t>(bufH) && (curL % static_cast<size_t>(bufH)) == 0) {
                size_t deduced = curL / static_cast<size_t>(bufH);
                if (deduced >= visRowBytes && deduced != absStride) {
                    absStride = deduced;
                }
            }
            if (absStride >= visRowBytes && curL >= absStride * static_cast<size_t>(visH)) {
                const int totalRows = std::max(visH, bufH);
                for (int y = 0; y < visH; ++y) {
                    const size_t sy = (stride < 0)
                        ? static_cast<size_t>(std::clamp(totalRows - 1 - y, 0, totalRows - 1))
                        : static_cast<size_t>(y);
                    if ((sy + 1) * absStride <= curL) {
                        std::memcpy(outBgra.data() + static_cast<size_t>(y) * visRowBytes, p + sy * absStride, visRowBytes);
                    }
                }
                copied = true;
            }
            buf->Unlock();
        }
    }

    if (!copied) return false;
    for (size_t i = 3; i < totalBytes; i += 4) outBgra[i] = 255;
    return true;
}

MfVideoFrameReader::MfVideoFrameReader() = default;
MfVideoFrameReader::~MfVideoFrameReader() { close(); }

void MfVideoFrameReader::refreshMediaType() {
    if (!reader_) return;
    ComPtr<IMFMediaType> curMt;
    if (FAILED(reader_->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), curMt.GetAddressOf())) || !curMt) {
        return;
    }
    UINT32 w = 0, h = 0;
    if (SUCCEEDED(MFGetAttributeSize(curMt.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w > 0 && h > 0) {
        bufW_ = static_cast<int>(w);
        bufH_ = static_cast<int>(h);
        if (visW_ <= 0 || visW_ > bufW_) visW_ = bufW_;
        if (visH_ <= 0 || visH_ > bufH_) visH_ = bufH_;
    }
    // 优先采用 MF_MT_MINIMUM_DISPLAY_APERTURE 精确裁掉 16px 宏块编码填充黑边
    MFVideoArea area{};
    UINT32 cb = 0;
    if (SUCCEEDED(curMt->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &cb)) &&
        cb == sizeof(area) && area.Area.cx > 0 && area.Area.cy > 0) {
        visW_ = std::min(bufW_, static_cast<int>(area.Area.cx));
        visH_ = std::min(bufH_, static_cast<int>(area.Area.cy));
    }
    UINT32 uStride = 0;
    if (SUCCEEDED(curMt->GetUINT32(MF_MT_DEFAULT_STRIDE, &uStride)) && uStride != 0) {
        stride_ = static_cast<LONG>(static_cast<INT32>(uStride));
    } else {
        stride_ = static_cast<LONG>(bufW_ * 4);
    }
    UINT32 frNum = 0, frDen = 1;
    if (SUCCEEDED(MFGetAttributeRatio(curMt.Get(), MF_MT_FRAME_RATE, &frNum, &frDen)) && frDen > 0 && frNum > 0) {
        const int fps = static_cast<int>(std::lround(static_cast<double>(frNum) / static_cast<double>(frDen)));
        if (fps > 0 && fps <= 240) fps_ = fps;
    }
}

bool MfVideoFrameReader::openInternal(const std::wstring& path, bool enableHw) {
    close();
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(attr.GetAddressOf(), 2);
    if (attr) {
        attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        if (enableHw) {
            attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        }
    }
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attr.Get(), reader_.GetAddressOf())) || !reader_) {
        close();
        return false;
    }
    reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE))) {
        close();
        return false;
    }

    // 先读原生编码尺寸作为显示尺寸初值（H.264 尚未解码前反映真实录屏尺寸，避免被 16px 对齐放大）
    ComPtr<IMFMediaType> nativeMt;
    if (SUCCEEDED(reader_->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nativeMt.GetAddressOf())) && nativeMt) {
        UINT32 nw = 0, nh = 0;
        if (SUCCEEDED(MFGetAttributeSize(nativeMt.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) && nw > 0 && nh > 0) {
            visW_ = static_cast<int>(nw);
            visH_ = static_cast<int>(nh);
        }
    }

    ComPtr<IMFMediaType> mt;
    MFCreateMediaType(mt.GetAddressOf());
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    if (FAILED(reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt.Get()))) {
        close();
        return false;
    }

    refreshMediaType();

    PROPVARIANT pv{};
    PropVariantInit(&pv);
    if (SUCCEEDED(reader_->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_UI8 && pv.uhVal.QuadPart > 0) {
            durationMs_ = static_cast<int64_t>(pv.uhVal.QuadPart / 10000ULL);
        }
    }
    PropVariantClear(&pv);
    openedPath_ = path;
    usingHardware_ = enableHw;
    lastDecodedMs_ = -1;
    frameId_ = 0;
    return visW_ > 0 && visH_ > 0;
}

bool MfVideoFrameReader::open(const std::wstring& path, bool preferHardware) {
    // 优先尝试硬件解码；若在老旧显卡/虚拟机环境不支持，自动透明回退纯软件解码绝不失败
    if (preferHardware && openInternal(path, true)) {
        return true;
    }
    return openInternal(path, false);
}

bool MfVideoFrameReader::openNv12(const std::wstring& path, bool preferHardware) {
    // 不启用 VIDEO_PROCESSING：让 source reader 直接吐解码器原生 NV12，避免每帧一次全画面 NV12->RGB32 转换。
    auto tryOpen = [&](bool hw) -> bool {
        close();
        ComPtr<IMFAttributes> attr;
        MFCreateAttributes(attr.GetAddressOf(), 2);
        if (attr && hw) attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attr.Get(), reader_.GetAddressOf())) || !reader_) {
            close();
            return false;
        }
        reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE))) {
            close();
            return false;
        }
        ComPtr<IMFMediaType> nativeMt;
        if (SUCCEEDED(reader_->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nativeMt.GetAddressOf())) && nativeMt) {
            UINT32 nw = 0, nh = 0;
            if (SUCCEEDED(MFGetAttributeSize(nativeMt.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) && nw > 0 && nh > 0) {
                visW_ = static_cast<int>(nw);
                visH_ = static_cast<int>(nh);
            }
        }
        ComPtr<IMFMediaType> mt;
        MFCreateMediaType(mt.GetAddressOf());
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        if (FAILED(reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt.Get()))) {
            close();
            return false;
        }
        refreshMediaType();
        PROPVARIANT pv{};
        PropVariantInit(&pv);
        if (SUCCEEDED(reader_->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &pv))) {
            if (pv.vt == VT_UI8 && pv.uhVal.QuadPart > 0) durationMs_ = static_cast<int64_t>(pv.uhVal.QuadPart / 10000ULL);
        }
        PropVariantClear(&pv);
        openedPath_ = path;
        usingHardware_ = hw;
        lastDecodedMs_ = -1;
        frameId_ = 0;
        nv12FrameId_ = 0;
        nv12Mode_ = true;
        return visW_ > 0 && visH_ > 0;
    };
    if (preferHardware && tryOpen(true)) return true;
    return tryOpen(false);
}

bool MfVideoFrameReader::openGpuNv12(const std::wstring& path, IMFDXGIDeviceManager* dxgiMgr) {
    close();
    if (!dxgiMgr || path.empty()) return false;
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(attr.GetAddressOf(), 3);
    if (!attr) return false;
    attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    attr->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiMgr);
    if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attr.Get(), reader_.GetAddressOf())) || !reader_) {
        close();
        return false;
    }
    reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
    if (FAILED(reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE))) {
        close();
        return false;
    }
    ComPtr<IMFMediaType> nativeMt;
    if (SUCCEEDED(reader_->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nativeMt.GetAddressOf())) && nativeMt) {
        UINT32 nw = 0, nh = 0;
        if (SUCCEEDED(MFGetAttributeSize(nativeMt.Get(), MF_MT_FRAME_SIZE, &nw, &nh)) && nw > 0 && nh > 0) {
            visW_ = static_cast<int>(nw);
            visH_ = static_cast<int>(nh);
        }
    }
    ComPtr<IMFMediaType> mt;
    MFCreateMediaType(mt.GetAddressOf());
    mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (FAILED(reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt.Get()))) {
        close();
        return false;
    }
    refreshMediaType();
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    if (SUCCEEDED(reader_->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_UI8 && pv.uhVal.QuadPart > 0) durationMs_ = static_cast<int64_t>(pv.uhVal.QuadPart / 10000ULL);
    }
    PropVariantClear(&pv);
    openedPath_ = path;
    usingHardware_ = true;
    lastDecodedMs_ = -1;
    frameId_ = 0;
    gpuFrameId_ = 0;
    gpuNv12Mode_ = true;
    return visW_ > 0 && visH_ > 0;
}

void MfVideoFrameReader::close() {
    reader_.Reset();
    openedPath_.clear();
    usingHardware_ = false;
    nv12Mode_ = false;
    lastFrameNv12_.clear();
    lastFrameNv12_.shrink_to_fit();
    nv12FrameId_ = 0;
    gpuNv12Mode_ = false;
    lastGpuTex_.Reset();
    lastGpuSample_.Reset();
    lastGpuSubresource_ = 0;
    gpuFrameId_ = 0;
    visW_ = visH_ = bufW_ = bufH_ = 0;
    stride_ = 0;
    fps_ = 0;
    durationMs_ = 0;
    lastDecodedMs_ = -1;
    frameId_ = 0;
    lastFrameBgra_.clear();
    lastFrameBgra_.shrink_to_fit();
}

bool MfVideoFrameReader::readFrameAt(int64_t targetMs, std::vector<uint8_t>& outBgra, int64_t* outActualMs) {
    if (!reader_ || visW_ <= 0 || visH_ <= 0) return false;
    if (durationMs_ > 0) targetMs = std::clamp<int64_t>(targetMs, 0, std::max<int64_t>(0, durationMs_ - 1));
    else targetMs = std::max<int64_t>(0, targetMs);

    // 若目标时间刚好与上次解码帧非常接近，直接零成本复用缓存帧
    if (lastDecodedMs_ >= 0 && std::abs(targetMs - lastDecodedMs_) <= 12 && !lastFrameBgra_.empty()) {
        outBgra = lastFrameBgra_;
        if (outActualMs) *outActualMs = lastDecodedMs_;
        return true;
    }

    // 向回跳或向前大跨度跳转（> 600ms）时先定位到之前的关键帧，再精准追帧到 targetMs
    if (lastDecodedMs_ < 0 || targetMs < lastDecodedMs_ || targetMs - lastDecodedMs_ > 600) {
        PROPVARIANT pos{};
        pos.vt = VT_I8;
        pos.hVal.QuadPart = targetMs * 10000LL;
        reader_->SetCurrentPosition(GUID_NULL, pos);
        lastDecodedMs_ = -1;
    }

    bool gotAny = false;
    std::vector<uint8_t> candBgra;
    int64_t candMs = -1;

    // 宽松步进上限（支持最高 240 帧 GOP），彻底杜绝时间轴画面不对应问题
    // 样本 -> BGRA：NV12 模式（预览硬解）先取原生 NV12 再本地转 BGRA；RGB32 模式保持原路径
    auto copySampleToBgra = [&](IMFSample* s, std::vector<uint8_t>& dst) -> bool {
        if (!nv12Mode_) return copyMfRgb32SampleToBgra(s, visW_, visH_, bufH_, stride_, dst);
        if (!copyNv12SampleCompact(s, bufW_, bufH_, lastFrameNv12_)) return false;
        dst.resize(static_cast<size_t>(visW_) * static_cast<size_t>(visH_) * 4);
        nv12ToBgra601(lastFrameNv12_.data(), bufW_, bufH_, visW_, visH_, dst.data());
        return true;
    };
    for (int iter = 0; iter < 240; ++iter) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                         0, &streamIdx, &flags, &ts, sample.GetAddressOf());
        if (FAILED(hr)) break;
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            refreshMediaType();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;

        const int64_t curMs = ts / 10000LL;
        lastDecodedMs_ = curMs;

        // 尚未追到目标时间戳时继续快速推进（避免中间帧白做拷贝）
        if (curMs + 16 < targetMs) {
            candMs = curMs;
            // 保留最后一帧 sample 以防下一帧就 EOF
            if (curMs + 120 >= targetMs) {
                if (copySampleToBgra(sample.Get(), candBgra)) {
                    gotAny = true;
                }
            }
            continue;
        }

        if (copySampleToBgra(sample.Get(), lastFrameBgra_)) {
            ++frameId_;
            outBgra = lastFrameBgra_;
            if (outActualMs) *outActualMs = curMs;
            return true;
        }
    }

    if (gotAny && !candBgra.empty()) {
        lastFrameBgra_ = std::move(candBgra);
        lastDecodedMs_ = candMs;
        ++frameId_;
        outBgra = lastFrameBgra_;
        if (outActualMs) *outActualMs = candMs;
        return true;
    }
    if (!lastFrameBgra_.empty()) {
        outBgra = lastFrameBgra_;
        if (outActualMs) *outActualMs = lastDecodedMs_;
        return true;
    }
    return false;
}

const uint8_t* MfVideoFrameReader::readFrameSequential(int64_t targetMs, uint64_t* outFrameId) {
    if (!reader_ || visW_ <= 0 || visH_ <= 0) return nullptr;
    if (durationMs_ > 0) targetMs = std::clamp<int64_t>(targetMs, 0, std::max<int64_t>(0, durationMs_ - 1));
    else targetMs = std::max<int64_t>(0, targetMs);

    // 关键加速：导出时间严格单调推进。只要已解帧时间戳 >= targetMs - 14（含时间戳轻微抖动或减速复帧），
    // 直接零拷贝返回当前缓冲，绝不倒退 SetCurrentPosition 重解整个 GOP！
    if (lastDecodedMs_ >= 0 && !lastFrameBgra_.empty() && targetMs <= lastDecodedMs_ + 14) {
        if (outFrameId) *outFrameId = frameId_;
        return lastFrameBgra_.data();
    }

    // 仅在首次非零起点或跨越中间删减段大跳（> 650ms）时才向前 Seek 关键帧
    if ((lastDecodedMs_ < 0 && targetMs > 80) || (lastDecodedMs_ >= 0 && targetMs - lastDecodedMs_ > 650)) {
        PROPVARIANT pos{};
        pos.vt = VT_I8;
        pos.hVal.QuadPart = targetMs * 10000LL;
        reader_->SetCurrentPosition(GUID_NULL, pos);
        lastDecodedMs_ = -1;
    }

    bool gotSample = false;
    ComPtr<IMFSample> lastSkippedSample;
    int64_t lastSkippedMs = -1;
    for (int iter = 0; iter < 240; ++iter) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                         0, &streamIdx, &flags, &ts, sample.GetAddressOf());
        if (FAILED(hr)) {
            // 若某些老旧显卡硬件解码器在首帧报异常，自动透明降级纯软件解码重开一次，绝不让导出失败
            if (usingHardware_ && frameId_ == 0 && !openedPath_.empty()) {
                std::wstring retryPath = openedPath_;
                if (openInternal(retryPath, false)) {
                    return readFrameSequential(targetMs, outFrameId);
                }
            }
            break;
        }
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            refreshMediaType();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;

        const int64_t curMs = ts / 10000LL;
        lastDecodedMs_ = curMs;
        gotSample = true;

        // 跳过跨删减段 seek 后追帧途中的过早帧（仅轻量暂存指针，零 RGB 拷贝）
        if (curMs + 14 < targetMs) {
            lastSkippedSample = sample;
            lastSkippedMs = curMs;
            continue;
        }
        if (copyMfRgb32SampleToBgra(sample.Get(), visW_, visH_, bufH_, stride_, lastFrameBgra_)) {
            ++frameId_;
            if (outFrameId) *outFrameId = frameId_;
            return lastFrameBgra_.data();
        }
    }

    // 兜底：若目标时间刚好贴近片尾触发 EOF 且之前已读到更早的有效 sample，拷贝该末帧绝不返回空指针
    if (lastFrameBgra_.empty() && lastSkippedSample) {
        if (copyMfRgb32SampleToBgra(lastSkippedSample.Get(), visW_, visH_, bufH_, stride_, lastFrameBgra_)) {
            lastDecodedMs_ = lastSkippedMs;
            ++frameId_;
            if (outFrameId) *outFrameId = frameId_;
            return lastFrameBgra_.data();
        }
    }

    if (!gotSample && usingHardware_ && frameId_ == 0 && !openedPath_.empty()) {
        std::wstring retryPath = openedPath_;
        if (openInternal(retryPath, false)) {
            return readFrameSequential(targetMs, outFrameId);
        }
    }
    if (!lastFrameBgra_.empty()) {
        if (outFrameId) *outFrameId = frameId_;
        return lastFrameBgra_.data();
    }
    return nullptr;
}

namespace {

// 把 MF NV12 样本拷成紧凑 width*height*3/2（Y 平面 + 交错 UV 平面），
// 步长按 IMF2DBuffer::Lock2D 给出的 pitch 逐行处理，pitch<0 或缓冲不足视为不支持。
bool copyNv12SampleCompact(IMFSample* sample, int w, int h, std::vector<uint8_t>& out) {
    if (!sample || w <= 0 || h <= 0 || (w & 1) != 0 || (h & 1) != 0) return false;
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->GetBufferByIndex(0, buf.GetAddressOf())) || !buf) return false;

    const size_t yBytes = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t totalBytes = yBytes + yBytes / 2;
    out.resize(totalBytes);

    ComPtr<IMF2DBuffer> buf2d;
    if (SUCCEEDED(buf.As(&buf2d)) && buf2d) {
        BYTE* p = nullptr;
        LONG pitch = 0;
        if (SUCCEEDED(buf2d->Lock2D(&p, &pitch)) && p) {
            bool ok = false;
            DWORD cb = 0;
            buf->GetCurrentLength(&cb);
            if (pitch > 0 && static_cast<size_t>(pitch) >= static_cast<size_t>(w) &&
                cb >= static_cast<size_t>(pitch) * static_cast<size_t>(h) * 3 / 2) {
                const size_t srcPitch = static_cast<size_t>(pitch);
                for (int y = 0; y < h; ++y) {
                    std::memcpy(out.data() + static_cast<size_t>(y) * w, p + static_cast<size_t>(y) * srcPitch,
                                static_cast<size_t>(w));
                }
                const uint8_t* uvSrc = p + srcPitch * static_cast<size_t>(h);
                uint8_t* uvDst = out.data() + yBytes;
                for (int y = 0; y < h / 2; ++y) {
                    std::memcpy(uvDst + static_cast<size_t>(y) * w, uvSrc + static_cast<size_t>(y) * srcPitch,
                                static_cast<size_t>(w));
                }
                ok = true;
            }
            buf2d->Unlock2D();
            return ok;
        }
    }

    BYTE* p = nullptr;
    DWORD cb = 0;
    if (FAILED(buf->Lock(&p, &cb, nullptr)) || !p) return false;
    bool ok = false;
    if (cb >= totalBytes) {
        std::memcpy(out.data(), p, totalBytes);
        ok = true;
    }
    buf->Unlock();
    return ok;
}

// NV12 -> 自顶向下 BGRA（BT.601 Studio Range 逆变换，与 convertBgraTopDownToNv12 的系数严格互逆）。
// 仅供剪辑界面预览把硬解原生 NV12 还原成 D2D 可直接上传的 BGRA，导出像素链路完全不经过这里。
// bufW/bufH 为编码尺寸（Y 平面尺寸），outW/outH 为显示孔径（可小于 buf，按左上角裁切）。
// 标量参考实现：作为 SSE2 版本的逐像素基准（CLI 自测比对用），不在性能路径上。
void nv12ToBgra601Ref(const uint8_t* nv12, int bufW, int bufH, int outW, int outH, uint8_t* outBgra) {
    if (!nv12 || !outBgra || bufW <= 0 || bufH <= 0 || outW <= 0 || outH <= 0) return;
    outW = std::min(outW, bufW);
    outH = std::min(outH, bufH);

    // 定点系数表（>>8）：Y 项 298，V->R 409，U->B 516，U/V->G 分别 -100/-208
    struct Tabs {
        int y[256];
        int rV[256];
        int bU[256];
        int gU[256];
        int gV[256];
        Tabs() {
            for (int i = 0; i < 256; ++i) {
                y[i] = 298 * (i - 16);
                rV[i] = 409 * (i - 128);
                bU[i] = 516 * (i - 128);
                gU[i] = -100 * (i - 128);
                gV[i] = -208 * (i - 128);
            }
        }
    };
    static const Tabs k;
    auto clamp255 = [](int v) -> uint8_t {
        return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
    };

    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + static_cast<size_t>(bufW) * static_cast<size_t>(bufH);
    const size_t outStride = static_cast<size_t>(outW) * 4;
    for (int y = 0; y < outH; ++y) {
        const uint8_t* yRow = yPlane + static_cast<size_t>(y) * static_cast<size_t>(bufW);
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * static_cast<size_t>(bufW);
        uint8_t* dst = outBgra + static_cast<size_t>(y) * outStride;
        for (int x = 0; x < outW; ++x) {
            const int Y = k.y[yRow[x]];
            const int u = uvRow[x & ~1];
            const int v = uvRow[(x & ~1) + 1];
            dst[x * 4 + 0] = clamp255((Y + k.bU[u] + 128) >> 8);
            dst[x * 4 + 1] = clamp255((Y + k.gU[u] + k.gV[v] + 128) >> 8);
            dst[x * 4 + 2] = clamp255((Y + k.rV[v] + 128) >> 8);
            dst[x * 4 + 3] = 255;
        }
    }
}

// 正式实现：SSE2 向量化（x64 基线指令集，无需运行期 CPUID 探测），逐 8 像素一组。
// 与参考实现的定点系数、取整、饱和规则完全一致，结果逐字节相同。
void nv12ToBgra601(const uint8_t* nv12, int bufW, int bufH, int outW, int outH, uint8_t* outBgra) {
    if (!nv12 || !outBgra || bufW <= 0 || bufH <= 0 || outW <= 0 || outH <= 0) return;
    const int w = std::min(outW, bufW);
    const int h = std::min(outH, bufH);
    if (w < 16) {
        nv12ToBgra601Ref(nv12, bufW, bufH, w, h, outBgra);
        return;
    }

    const __m128i zero = _mm_setzero_si128();
    const __m128i kBU = _mm_set1_epi32((516 << 16) | 298);        // 298*Y + 516*U
    const __m128i kRV = _mm_set1_epi32((409 << 16) | 298);        // 298*Y + 409*V
    const __m128i kGU = _mm_set1_epi32((static_cast<uint16_t>(-100) << 16) | 298); // 298*Y - 100*U
    const __m128i kGV = _mm_set1_epi32((static_cast<uint16_t>(-208) << 16) | 0);   //      - 208*V
    // 常数项：298*(y-16) 与 516*(u-128)/409*(v-128)/-100*(u-128)/-208*(v-128) 的展开补偿，再 +128 做四舍五入
    const __m128i offB = _mm_set1_epi32(-70688);
    const __m128i offR = _mm_set1_epi32(-56992);
    const __m128i offG = _mm_set1_epi32(34784);
    const __m128i vAlpha = _mm_set1_epi8(static_cast<char>(0xFF));

    const uint8_t* yPlane = nv12;
    const uint8_t* uvPlane = nv12 + static_cast<size_t>(bufW) * static_cast<size_t>(bufH);
    const size_t outStride = static_cast<size_t>(w) * 4;

    for (int y = 0; y < h; ++y) {
        const uint8_t* yRow = yPlane + static_cast<size_t>(y) * static_cast<size_t>(bufW);
        const uint8_t* uvRow = uvPlane + static_cast<size_t>(y / 2) * static_cast<size_t>(bufW);
        uint8_t* dst = outBgra + static_cast<size_t>(y) * outStride;

        int x = 0;
        for (; x + 8 <= w; x += 8) {
            const __m128i yb = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(yRow + x)), zero);
            const __m128i uv8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(uvRow + (x & ~1)));
            // 每字节复制成对：低 4 像素用 u0/u1，高 4 像素用 u2/u3
            const __m128i uvLo = _mm_unpacklo_epi8(uv8, uv8);                    // [u0,u0,v0,v0,u1,u1,v1,v1]
            const __m128i uvHiSrc = _mm_srli_si128(uv8, 4);                      // 低 8 字节 = u2,v2,u3,v3
            const __m128i uvHi = _mm_unpacklo_epi8(uvHiSrc, uvHiSrc);            // [u2,u2,v2,v2,u3,u3,v3,v3]

            const __m128i wLo = _mm_unpacklo_epi8(uvLo, zero); // int16 [u0,u0,v0,v0,u1,u1,v1,v1]
            const __m128i wHi = _mm_unpacklo_epi8(uvHi, zero); // int16 [u2,u2,v2,v2,u3,u3,v3,v3]
            const __m128i uLo = _mm_shuffle_epi32(wLo, _MM_SHUFFLE(2, 0, 2, 0)); // int16 [u0,u0,u1,u1,...]
            const __m128i vLo = _mm_shuffle_epi32(wLo, _MM_SHUFFLE(3, 1, 3, 1)); // int16 [v0,v0,v1,v1,...]
            const __m128i uHi = _mm_shuffle_epi32(wHi, _MM_SHUFFLE(2, 0, 2, 0)); // int16 [..,u2,u2,u3,u3]
            const __m128i vHi = _mm_shuffle_epi32(wHi, _MM_SHUFFLE(3, 1, 3, 1)); // int16 [..,v2,v2,v3,v3]

            const __m128i yuL = _mm_unpacklo_epi16(yb, uLo); // [y0,u0, y1,u0, y2,u1, y3,u1]
            const __m128i yvL = _mm_unpacklo_epi16(yb, vLo);
            const __m128i yuH = _mm_unpackhi_epi16(yb, uHi); // [y4,u2, y5,u2, y6,u3, y7,u3]
            const __m128i yvH = _mm_unpackhi_epi16(yb, vHi);

            __m128i bL = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(yuL, kBU), offB), 8);
            __m128i bH = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(yuH, kBU), offB), 8);
            __m128i rL = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(yvL, kRV), offR), 8);
            __m128i rH = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(yvH, kRV), offR), 8);
            __m128i gL = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(yuL, kGU),
                                                                 _mm_madd_epi16(yvL, kGV)), offG), 8);
            __m128i gH = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(_mm_madd_epi16(yuH, kGU),
                                                                 _mm_madd_epi16(yvH, kGV)), offG), 8);

            const __m128i b8 = _mm_packus_epi16(_mm_packs_epi32(bL, bH), zero);
            const __m128i g8 = _mm_packus_epi16(_mm_packs_epi32(gL, gH), zero);
            const __m128i r8 = _mm_packus_epi16(_mm_packs_epi32(rL, rH), zero);

            const __m128i bg = _mm_unpacklo_epi8(b8, g8);  // [b0,g0,b1,g1,...]
            const __m128i ra = _mm_unpacklo_epi8(r8, vAlpha);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + static_cast<size_t>(x) * 4),
                             _mm_unpacklo_epi16(bg, ra));  // b0,g0,r0,a0, b1,... b3,a3
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + static_cast<size_t>(x + 4) * 4),
                             _mm_unpackhi_epi16(bg, ra));  // b4,... b7,a7
        }
        // 尾部不足 8 像素：交回标量参考实现，保证与向量段逐字节一致
        if (x < w) {
            for (; x < w; ++x) {
                const int Y = 298 * (static_cast<int>(yRow[x]) - 16);
                const int u = uvRow[x & ~1];
                const int v = uvRow[(x & ~1) + 1];
                auto cl = [](int t) -> uint8_t { return static_cast<uint8_t>(t < 0 ? 0 : (t > 255 ? 255 : t)); };
                dst[x * 4 + 0] = cl((Y + 516 * (u - 128) + 128) >> 8);
                dst[x * 4 + 1] = cl((Y - 100 * (u - 128) - 208 * (v - 128) + 128) >> 8);
                dst[x * 4 + 2] = cl((Y + 409 * (v - 128) + 128) >> 8);
                dst[x * 4 + 3] = 255;
            }
        }
    }
}

} // namespace

// CLI 自测：NV12 -> BGRA 必须与 convertBgraTopDownToNv12 严格互逆（预览颜色不失真）
int runNv12ConvertSelfTest() {
    constexpr int w = 320;
    constexpr int h = 144;
    std::vector<uint8_t> src(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t* p = src.data() + (static_cast<size_t>(y) * w + x) * 4;
            p[0] = static_cast<uint8_t>((x * 255) / (w - 1));                  // B
            p[1] = static_cast<uint8_t>((y * 255) / (h - 1));                  // G
            p[2] = static_cast<uint8_t>(((x + y) * 255) / (w + h - 2));         // R
            p[3] = 255;
        }
    }
    std::vector<uint8_t> nv12(static_cast<size_t>(w) * h * 3 / 2);
    convertBgraTopDownToNv12(src.data(), w, h, nv12.data());
    std::vector<uint8_t> back(static_cast<size_t>(w) * h * 4);
    nv12ToBgra601(nv12.data(), w, h, w, h, back.data());

    // SSE2 向量实现必须与标量参考实现逐字节一致（防止向量化引入色偏/错位）
    std::vector<uint8_t> ref(back.size());
    nv12ToBgra601Ref(nv12.data(), w, h, w, h, ref.data());
    size_t vecDiff = 0;
    for (size_t i = 0; i < ref.size(); ++i) {
        if (ref[i] != back[i]) ++vecDiff;
    }

    long long sum = 0;
    int worst = 0;
    for (size_t i = 0; i < src.size(); ++i) {
        if ((i & 3) == 3) continue;
        const int d = std::abs(static_cast<int>(src[i]) - static_cast<int>(back[i]));
        sum += d;
        if (d > worst) worst = d;
    }
    const double mad = static_cast<double>(sum) / static_cast<double>(w) / static_cast<double>(h) / 3.0;

    // 孔径裁切：outH < 编码高度时，输出必须与整幅转换的对应区域逐字节一致
    std::vector<uint8_t> cropped(static_cast<size_t>(w) * 100 * 4);
    nv12ToBgra601(nv12.data(), w, h, w, 100, cropped.data());
    int cropBad = 0;
    for (int y = 0; y < 100; ++y) {
        if (std::memcmp(cropped.data() + static_cast<size_t>(y) * w * 4,
                        back.data() + static_cast<size_t>(y) * w * 4, static_cast<size_t>(w) * 4) != 0) {
            ++cropBad;
        }
    }

    const bool ok = mad < 4.0 && cropBad == 0 && vecDiff == 0;
    std::printf("NV12-CONVERT mad=%.2f worst=%d crop_bad_rows=%d vec_diff=%llu ok=%d\n",
                mad, worst, cropBad, static_cast<unsigned long long>(vecDiff), ok ? 1 : 0);

    // 1080p 转换吞吐（预览每帧预算 16.6ms，必须留出余量）
    {
        constexpr int bw = 1920, bh = 1080, kIter = 20;
        std::vector<uint8_t> bigNv12(static_cast<size_t>(bw) * bh * 3 / 2, 128);
        std::vector<uint8_t> bigOut(static_cast<size_t>(bw) * bh * 4);
        LARGE_INTEGER fq{}, t0{}, t1{};
        QueryPerformanceFrequency(&fq);
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < kIter; ++i) nv12ToBgra601(bigNv12.data(), bw, bh, bw, bh, bigOut.data());
        QueryPerformanceCounter(&t1);
        const double ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 /
                          static_cast<double>(fq.QuadPart) / static_cast<double>(kIter);
        std::printf("NV12-CONVERT 1080p conv=%.2fms/frame\n", ms);
    }
    return ok ? 0 : 1;
}


// CLI 诊断：把「解码」与「解码后的色彩转换」分开计时。
// RGB32 路径（= 导出一旦有任何效果就必须走的那条）= ReadSample 解码 + Media Foundation
// Video Processor 的 NV12->RGB32 转换 + 拷进自顶向下 BGRA 缓冲；
// NV12 路径 = 只有解码 + 紧凑拷贝。两者之差就是每帧被色彩转换吃掉的固定成本。
// 纯测量：不参与任何导出/预览路径，不影响成品。
int runDecodeProfileCli(const std::wstring& cmdLine) {
    constexpr wchar_t kPrefix[] = L"--decode-profile-test=";
    size_t pos = cmdLine.find(kPrefix);
    if (pos == std::wstring::npos) {
        std::printf("DECODE-PROFILE ERROR: missing --decode-profile-test=<mp4>\n");
        return 2;
    }
    pos += wcslen(kPrefix);
    std::wstring path;
    if (pos < cmdLine.size() && cmdLine[pos] == L'"') {
        const size_t end = cmdLine.find(L'"', pos + 1);
        path = (end == std::wstring::npos) ? cmdLine.substr(pos + 1) : cmdLine.substr(pos + 1, end - pos - 1);
    } else {
        const size_t end = cmdLine.find_first_of(L" \t", pos);
        path = (end == std::wstring::npos) ? cmdLine.substr(pos) : cmdLine.substr(pos, end - pos);
    }

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::printf("DECODE-PROFILE ERROR: MFStartup failed\n");
        return 3;
    }

    LARGE_INTEGER fq{}, c{};
    QueryPerformanceFrequency(&fq);
    auto nowMs = [&]() -> long long {
        QueryPerformanceCounter(&c);
        return static_cast<long long>(c.QuadPart * 1000 / fq.QuadPart);
    };

    double per[2] = { 0.0, 0.0 };
    long long total[2] = { 0, 0 };
    long long openMs[2] = { -1, -1 };
    int framesDone = 0, visW = 0, visH = 0, visFps = 0;
    int rc = 0;

    for (int mode = 0; mode < 2; ++mode) {
        MfVideoFrameReader r;
        const long long openT0 = nowMs();
        const bool opened = (mode == 0) ? r.open(path, true) : r.openNv12(path, true);
        openMs[mode] = nowMs() - openT0;
        if (!opened) {
            std::printf("DECODE-PROFILE mode=%s open=FAIL (%lldms)\n",
                        mode == 0 ? "rgba" : "nv12", openMs[mode]);
            if (mode == 0) { rc = 4; break; }
            continue;
        }
        if (mode == 0) {
            visW = r.width();
            visH = r.height();
            visFps = r.fps() > 0 ? r.fps() : 30;
        } else if (r.width() != visW || r.height() != visH) {
            std::printf("DECODE-PROFILE mode=nv12 size_mismatch %dx%d\n", r.width(), r.height());
            continue;
        }

        const int64_t stepMs = 1000 / visFps;
        const int64_t durMs = r.durationMs();
        const int n = static_cast<int>(durMs / stepMs);
        if (n <= 0) {
            std::printf("DECODE-PROFILE mode=%s empty_source dur=%lld\n",
                        mode == 0 ? "rgba" : "nv12", static_cast<long long>(durMs));
            continue;
        }

        int got = 0;
        const long long t0 = nowMs();
        for (int i = 0; i < n; ++i) {
            const uint8_t* p = (mode == 0)
                ? r.readFrameSequential(static_cast<int64_t>(i) * stepMs, nullptr)
                : r.readFrameSequentialNv12(static_cast<int64_t>(i) * stepMs, nullptr);
            if (p) ++got;
        }
        total[mode] = nowMs() - t0;
        per[mode] = got > 0 ? static_cast<double>(total[mode]) / got : 0.0;
        if (mode == 0) framesDone = got;
        std::printf("DECODE-PROFILE mode=%s open=%lldms frames=%d total=%lldms per=%.2fms\n",
                    mode == 0 ? "rgba" : "nv12", openMs[mode], got, total[mode], per[mode]);
        r.close();
    }

    if (openMs[1] >= 0 && per[0] > 0.0 && per[1] > 0.0) {
        std::printf("DECODE-PROFILE %dx%d@%dfps frames=%d convert=%.2fms/frame (rgba %.2f - nv12 %.2f)\n",
                    visW, visH, visFps, framesDone, per[0] - per[1], per[0], per[1]);
    }

    MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    return rc;
}

// CLI 诊断：同一源帧的两条色彩路径逐像素比对。
// A = 解码器直接给 RGB32（导出有效果时现走的 MF Video Processor 转换）
// B = 解码器给原生 NV12，再由本机 nv12ToBgra601 做 BT.601 逆变换
// 两者 MAD / 均值差就是"绕过 MF 转换"会给成品带来的色彩改变量。纯测量，不参与导出。
int runDecodeColorCompareCli(const std::wstring& cmdLine) {
    constexpr wchar_t kPrefix[] = L"--decode-color-compare=";
    size_t pos = cmdLine.find(kPrefix);
    if (pos == std::wstring::npos) {
        std::printf("DECODE-COLOR ERROR: missing --decode-color-compare=<mp4>\n");
        return 2;
    }
    pos += wcslen(kPrefix);
    std::wstring path;
    if (pos < cmdLine.size() && cmdLine[pos] == L'"') {
        const size_t end = cmdLine.find(L'"', pos + 1);
        path = (end == std::wstring::npos) ? cmdLine.substr(pos + 1) : cmdLine.substr(pos + 1, end - pos - 1);
    } else {
        const size_t end = cmdLine.find_first_of(L" \t", pos);
        path = (end == std::wstring::npos) ? cmdLine.substr(pos) : cmdLine.substr(pos, end - pos);
    }

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::printf("DECODE-COLOR ERROR: MFStartup failed\n");
        return 3;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    // 顺序两遍（不并行打开两个硬解 reader）：先取 RGB32 版，再用 NV12 版对齐同一时间点比对。
    // 单文件双硬解会话在部分驱动上不安全，这里刻意规避，测量结果不受影响。
    constexpr int kSamples = 5;
    int64_t sampleMs[kSamples] = {};
    int sampleUsed = 0;
    int w = 0, h = 0;
    std::vector<uint8_t> rgbaFrames;   // kSamples 帧连续存放

    {
        MfVideoFrameReader rgba;
        if (!rgba.open(path, true)) {
            std::printf("DECODE-COLOR ERROR: rgba open failed\n");
            MFShutdown();
            if (SUCCEEDED(coHr)) CoUninitialize();
            return 4;
        }
        w = rgba.width();
        h = rgba.height();
        const int fps = rgba.fps() > 0 ? rgba.fps() : 30;
        const int64_t stepMs = 1000 / fps;
        const int frameCount = static_cast<int>(rgba.durationMs() / stepMs);
        if (w <= 0 || h <= 0 || frameCount <= 0) {
            std::printf("DECODE-COLOR ERROR: bad source %dx%d frames=%d\n", w, h, frameCount);
            MFShutdown();
            if (SUCCEEDED(coHr)) CoUninitialize();
            return 5;
        }
        const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
        rgbaFrames.assign(bytes * kSamples, 0);
        for (int k = 0; k < kSamples; ++k) {
            const int idx = (frameCount <= 1) ? 0
                : static_cast<int>(static_cast<long long>(k) * (frameCount - 1) / (kSamples - 1));
            const int64_t ms = static_cast<int64_t>(idx) * stepMs;
            const uint8_t* a = rgba.readFrameSequential(ms, nullptr);
            if (!a) break;
            std::memcpy(rgbaFrames.data() + bytes * sampleUsed, a, bytes);
            sampleMs[sampleUsed] = ms;
            ++sampleUsed;
        }
        rgba.close();
        std::printf("DECODE-COLOR got rgba samples=%d %dx%d\n", sampleUsed, w, h);
    }
    if (sampleUsed != kSamples) {
        std::printf("DECODE-COLOR ERROR: only %d/%d rgba frames\n", sampleUsed, kSamples);
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 6;
    }

    long long sumAbs = 0, px = 0, sumA[3] = { 0, 0, 0 }, sumB[3] = { 0, 0, 0 };
    long long cnt8 = 0, cnt16 = 0, cnt32 = 0;
    int maxAbs = 0, compared = 0;
    {
        MfVideoFrameReader nv12;
        if (!nv12.openNv12(path, true) || nv12.width() != w || nv12.height() != h) {
            std::printf("DECODE-COLOR ERROR: nv12 open/size mismatch %dx%d\n", nv12.width(), nv12.height());
            MFShutdown();
            if (SUCCEEDED(coHr)) CoUninitialize();
            return 7;
        }
        const size_t bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
        std::vector<uint8_t> conv(bytes);
        for (int k = 0; k < sampleUsed; ++k) {
            const uint8_t* v = nv12.readFrameSequentialNv12(sampleMs[k], nullptr);
            if (!v) continue;
            nv12ToBgra601(v, w, h, w, h, conv.data());
            const uint8_t* a = rgbaFrames.data() + bytes * k;
            for (size_t i = 0; i + 3 < bytes; i += 4) {
                int worstCh = 0;
                for (int c = 0; c < 3; ++c) {
                    const int d = static_cast<int>(a[i + c]) - static_cast<int>(conv[i + c]);
                    const int ad = d < 0 ? -d : d;
                    sumAbs += ad;
                    ++px;
                    if (ad > maxAbs) maxAbs = ad;
                    if (ad > worstCh) worstCh = ad;
                    sumA[c] += a[i + c];
                    sumB[c] += conv[i + c];
                }
                if (worstCh > 8) ++cnt8;
                if (worstCh > 16) ++cnt16;
                if (worstCh > 32) ++cnt32;
            }
            ++compared;
        }
        nv12.close();
    }
    if (compared <= 0 || px <= 0) {
        std::printf("DECODE-COLOR ERROR: no comparable frame\n");
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 8;
    }

    const double mad = static_cast<double>(sumAbs) / static_cast<double>(px);
    const double totalPx = static_cast<double>(px) / 3.0;
    std::printf("DECODE-COLOR %dx%d samples=%d mad=%.3f max=%d meanB=%+.2f meanG=%+.2f meanR=%+.2f\n",
                w, h, compared, mad, maxAbs,
                static_cast<double>(sumA[0] - sumB[0]) / totalPx,
                static_cast<double>(sumA[1] - sumB[1]) / totalPx,
                static_cast<double>(sumA[2] - sumB[2]) / totalPx);
    std::printf("DECODE-COLOR spread >8=%.3f%% >16=%.3f%% >32=%.3f%% (of %lld px)\n",
                100.0 * static_cast<double>(cnt8) / totalPx,
                100.0 * static_cast<double>(cnt16) / totalPx,
                100.0 * static_cast<double>(cnt32) / totalPx,
                static_cast<long long>(totalPx));

    MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    return (mad < 2.0) ? 0 : 9;
}

// CLI 诊断：两个 mp4 按帧序号逐帧比对解码原生 NV12，量化"导出改动对成片"的像素影响。
// 用法：YGShot.exe --clip-diff="A.mp4" "B.mp4"（A=新版成品，B=旧版成品或源片）
int runClipDiffCli(const std::wstring& cmdLine) {
    constexpr wchar_t kPrefix[] = L"--clip-diff=";
    const size_t found = cmdLine.find(kPrefix);
    if (found == std::wstring::npos) {
        std::printf("CLIP-DIFF ERROR: missing --clip-diff=\"A.mp4\" \"B.mp4\"\n");
        return 2;
    }

    std::vector<std::wstring> paths;
    size_t pos = found + wcslen(kPrefix);
    while (pos < cmdLine.size() && paths.size() < 2) {
        while (pos < cmdLine.size() && (cmdLine[pos] == L' ' || cmdLine[pos] == L'\t')) ++pos;
        if (pos >= cmdLine.size()) break;
        if (cmdLine[pos] == L'"') {
            const size_t end = cmdLine.find(L'"', pos + 1);
            if (end == std::wstring::npos) break;
            paths.push_back(cmdLine.substr(pos + 1, end - pos - 1));
            pos = end + 1;
        } else {
            const size_t end = cmdLine.find_first_of(L" \t", pos);
            paths.push_back(cmdLine.substr(pos, end == std::wstring::npos ? std::wstring::npos : end - pos));
            pos = (end == std::wstring::npos) ? cmdLine.size() : end;
        }
    }
    if (paths.size() < 2) {
        std::printf("CLIP-DIFF ERROR: need two paths\n");
        return 2;
    }

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (!SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::printf("CLIP-DIFF ERROR: MFStartup failed\n");
        return 3;
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    MfVideoFrameReader ra, rb;
    const bool okA = ra.openNv12(paths[0], true);
    const bool okB = okA && rb.openNv12(paths[1], true);
    const int w = ra.width(), h = ra.height();
    if (!okA || !okB || w <= 0 || h <= 0 || rb.width() != w || rb.height() != h) {
        std::printf("CLIP-DIFF ERROR: open/size A=%d(%dx%d) B=%d(%dx%d)\n",
                    okA ? 1 : 0, ra.width(), ra.height(), okB ? 1 : 0, rb.width(), rb.height());
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 4;
    }

    const int fpsA = ra.fps(), fpsB = rb.fps();
    if (fpsA != fpsB || fpsA <= 0) {
        std::printf("CLIP-DIFF ERROR: fps mismatch A=%d B=%d\n", fpsA, fpsB);
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 5;
    }

    const int64_t stepMs = 1000 / fpsA;
    const int64_t durMs = std::min<int64_t>(ra.durationMs(), rb.durationMs());
    const int frames = (stepMs > 0) ? static_cast<int>(durMs / stepMs) : 0;
    if (frames <= 0) {
        std::printf("CLIP-DIFF ERROR: no frame\n");
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 6;
    }

    const size_t yBytes = static_cast<size_t>(w) * static_cast<size_t>(h);
    auto planeDiff = [](const uint8_t* a, const uint8_t* b, size_t n, long long* sumAbs, int* maxAbs) {
        __m128i acc = _mm_setzero_si128();
        __m128i vmax = _mm_setzero_si128();
        size_t i = 0;
        for (; i + 16 <= n; i += 16) {
            const __m128i x = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i));
            const __m128i y = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i));
            acc = _mm_add_epi32(acc, _mm_sad_epu8(x, y));
            vmax = _mm_max_epu8(vmax, _mm_max_epu8(_mm_subs_epu8(x, y), _mm_subs_epu8(y, x)));
        }
        int32_t lanes[4];
        _mm_storeu_si128(reinterpret_cast<__m128i*>(lanes), acc);
        long long s = static_cast<long long>(lanes[0]) + lanes[1] + lanes[2] + lanes[3];
        uint8_t mx[16];
        _mm_storeu_si128(reinterpret_cast<__m128i*>(mx), vmax);
        int m = 0;
        for (int k = 0; k < 16; ++k) if (mx[k] > m) m = mx[k];
        for (; i < n; ++i) {
            const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
            s += d;
            if (d > m) m = d;
        }
        *sumAbs = s;
        *maxAbs = m;
    };

    long long sumY = 0, sumUV = 0, pxY = 0, pxUV = 0;
    int maxY = 0, maxUV = 0;
    double meanDMin = 1e9, meanDMax = -1e9, frameMadMax = 0.0;
    int worstFrame = -1, got = 0;
    for (int i = 0; i < frames; ++i) {
        const int64_t ms = static_cast<int64_t>(i) * stepMs;
        const uint8_t* fa = ra.readFrameSequentialNv12(ms, nullptr);
        const uint8_t* fb = rb.readFrameSequentialNv12(ms, nullptr);
        if (!fa || !fb) continue;

        long long sy = 0, suv = 0;
        int my = 0, muv = 0;
        planeDiff(fa, fb, yBytes, &sy, &my);
        planeDiff(fa + yBytes, fb + yBytes, yBytes / 2, &suv, &muv);
        sumY += sy; sumUV += suv;
        pxY += static_cast<long long>(yBytes);
        pxUV += static_cast<long long>(yBytes / 2);
        if (my > maxY) maxY = my;
        if (muv > maxUV) maxUV = muv;

        // 每帧 Y 均值差：用来抓"静态段与合成段色彩路径不一致"造成的帧间跳变
        long long meanA = 0, meanB = 0;
        for (size_t k = 0; k < yBytes; ++k) { meanA += fa[k]; meanB += fb[k]; }
        const double meanD = static_cast<double>(meanA - meanB) / static_cast<double>(yBytes);
        if (meanD < meanDMin) meanDMin = meanD;
        if (meanD > meanDMax) meanDMax = meanD;
        const double fm = static_cast<double>(sy) / static_cast<double>(yBytes);
        if (fm > frameMadMax) { frameMadMax = fm; worstFrame = i; }
        ++got;
    }

    if (got <= 0 || pxY <= 0) {
        std::printf("CLIP-DIFF ERROR: no comparable frame\n");
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 7;
    }

    const double madY = static_cast<double>(sumY) / static_cast<double>(pxY);
    const double madUV = (pxUV > 0) ? static_cast<double>(sumUV) / static_cast<double>(pxUV) : 0.0;
    std::printf("CLIP-DIFF %dx%d@%dfps frames=%d\n", w, h, fpsA, got);
    std::printf("CLIP-DIFF Y mad=%.3f max=%d | UV mad=%.3f max=%d\n", madY, maxY, madUV, maxUV);
    std::printf("CLIP-DIFF meanD[min=%+.3f max=%+.3f] worstFrame=%d mad=%.3f\n",
                meanDMin, meanDMax, worstFrame, frameMadMax);

    MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    return (madY < 2.0) ? 0 : 8;
}


const uint8_t* MfVideoFrameReader::readFrameSequentialNv12(int64_t targetMs, uint64_t* outFrameId) {
    if (!reader_ || !nv12Mode_ || visW_ <= 0 || visH_ <= 0) return nullptr;
    if ((visW_ & 1) != 0 || (visH_ & 1) != 0) return nullptr; // NV12 要求偶数宽高，否则交回 BGRA 路径
    if (durationMs_ > 0) targetMs = std::clamp<int64_t>(targetMs, 0, std::max<int64_t>(0, durationMs_ - 1));
    else targetMs = std::max<int64_t>(0, targetMs);

    if (lastDecodedMs_ >= 0 && !lastFrameNv12_.empty() && targetMs <= lastDecodedMs_ + 14) {
        if (outFrameId) *outFrameId = nv12FrameId_;
        return lastFrameNv12_.data();
    }
    if ((lastDecodedMs_ < 0 && targetMs > 80) || (lastDecodedMs_ >= 0 && targetMs - lastDecodedMs_ > 650)) {
        PROPVARIANT pos{};
        pos.vt = VT_I8;
        pos.hVal.QuadPart = targetMs * 10000LL;
        reader_->SetCurrentPosition(GUID_NULL, pos);
        lastDecodedMs_ = -1;
    }

    const int wantW = visW_;
    const int wantH = visH_;
    ComPtr<IMFSample> lastSkippedSample;
    int64_t lastSkippedMs = -1;
    for (int iter = 0; iter < 240; ++iter) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                         0, &streamIdx, &flags, &ts, sample.GetAddressOf());
        if (FAILED(hr)) break;
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            refreshMediaType();
            if (visW_ != wantW || visH_ != wantH) return nullptr; // 尺寸中途变化：整体回退 BGRA 路径
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;

        const int64_t curMs = ts / 10000LL;
        lastDecodedMs_ = curMs;
        if (curMs + 14 < targetMs) {
            lastSkippedSample = sample;
            lastSkippedMs = curMs;
            continue;
        }
        if (copyNv12SampleCompact(sample.Get(), wantW, wantH, lastFrameNv12_)) {
            ++frameId_;
            nv12FrameId_ = frameId_;
            if (outFrameId) *outFrameId = frameId_;
            return lastFrameNv12_.data();
        }
        return nullptr; // 布局不受支持：交回 BGRA 路径
    }

    if (lastFrameNv12_.empty() && lastSkippedSample) {
        if (copyNv12SampleCompact(lastSkippedSample.Get(), wantW, wantH, lastFrameNv12_)) {
            lastDecodedMs_ = lastSkippedMs;
            ++frameId_;
            nv12FrameId_ = frameId_;
            if (outFrameId) *outFrameId = frameId_;
            return lastFrameNv12_.data();
        }
    }
    if (!lastFrameNv12_.empty()) {
        if (outFrameId) *outFrameId = nv12FrameId_;
        return lastFrameNv12_.data();
    }
    return nullptr;
}

bool MfVideoFrameReader::readFrameSequentialGpuNv12(int64_t targetMs, GpuNv12Frame& out) {
    out = {};
    if (!reader_ || !gpuNv12Mode_ || visW_ <= 0 || visH_ <= 0) return false;
    if (durationMs_ > 0) targetMs = std::clamp<int64_t>(targetMs, 0, std::max<int64_t>(0, durationMs_ - 1));
    else targetMs = std::max<int64_t>(0, targetMs);

    if (lastDecodedMs_ >= 0 && lastGpuTex_ && targetMs <= lastDecodedMs_ + 14) {
        out.tex = lastGpuTex_.Get();
        out.subresource = lastGpuSubresource_;
        out.frameId = gpuFrameId_;
        return true;
    }
    if ((lastDecodedMs_ < 0 && targetMs > 80) || (lastDecodedMs_ >= 0 && targetMs - lastDecodedMs_ > 650)) {
        PROPVARIANT pos{};
        pos.vt = VT_I8;
        pos.hVal.QuadPart = targetMs * 10000LL;
        reader_->SetCurrentPosition(GUID_NULL, pos);
        lastDecodedMs_ = -1;
    }

    auto extractTex = [&](IMFSample* s, ComPtr<ID3D11Texture2D>& texOut, UINT& subOut) -> bool {
        if (!s) return false;
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(s->GetBufferByIndex(0, buf.GetAddressOf())) || !buf) return false;
        ComPtr<IMFDXGIBuffer> db;
        if (FAILED(buf.As(&db)) || !db) return false;
        if (FAILED(db->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(texOut.ReleaseAndGetAddressOf()))) || !texOut) {
            return false;
        }
        if (FAILED(db->GetSubresourceIndex(&subOut))) return false;
        return true;
    };

    ComPtr<IMFSample> lastSkippedSample;
    int64_t lastSkippedMs = -1;
    for (int iter = 0; iter < 240; ++iter) {
        DWORD streamIdx = 0, flags = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> sample;
        HRESULT hr = reader_->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                         0, &streamIdx, &flags, &ts, sample.GetAddressOf());
        if (FAILED(hr)) return false;
        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
            refreshMediaType();
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        if (!sample) continue;

        const int64_t curMs = ts / 10000LL;
        lastDecodedMs_ = curMs;
        if (curMs + 14 < targetMs) {
            lastSkippedSample = sample;
            lastSkippedMs = curMs;
            continue;
        }
        ComPtr<ID3D11Texture2D> tex;
        UINT sub = 0;
        if (!extractTex(sample.Get(), tex, sub)) return false;
        lastGpuSample_ = sample;
        lastGpuTex_ = tex;
        lastGpuSubresource_ = sub;
        ++frameId_;
        gpuFrameId_ = frameId_;
        out.tex = lastGpuTex_.Get();
        out.subresource = lastGpuSubresource_;
        out.frameId = gpuFrameId_;
        return true;
    }

    if (!lastGpuTex_ && lastSkippedSample) {
        ComPtr<ID3D11Texture2D> tex;
        UINT sub = 0;
        if (extractTex(lastSkippedSample.Get(), tex, sub)) {
            lastGpuSample_ = lastSkippedSample;
            lastGpuTex_ = tex;
            lastGpuSubresource_ = sub;
            lastDecodedMs_ = lastSkippedMs;
            ++frameId_;
            gpuFrameId_ = frameId_;
            out.tex = lastGpuTex_.Get();
            out.subresource = lastGpuSubresource_;
            out.frameId = gpuFrameId_;
            return true;
        }
    }
    if (lastGpuTex_) {
        out.tex = lastGpuTex_.Get();
        out.subresource = lastGpuSubresource_;
        out.frameId = gpuFrameId_;
        return true;
    }
    return false;
}

void convertBgraTopDownToNv12(const uint8_t* bgra, int w, int h, uint8_t* nv12Out) {
    if (!bgra || !nv12Out || w <= 0 || h <= 0 || (w & 1) != 0 || (h & 1) != 0) return;

    uint8_t* yPlane = nv12Out;
    uint8_t* uvPlane = nv12Out + static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t stride = static_cast<size_t>(w) * 4;

    // 单遍 2x8 块 SSE2 向量化 BGRA -> NV12（BT.601 Studio Range Y[16..235] UV[16..240]，比双遍标量快 6~10 倍！）
    const __m128i vZero = _mm_setzero_si128();
    const __m128i vMaskFF = _mm_set1_epi32(0xFF);
    const __m128i v66 = _mm_set1_epi16(66);
    const __m128i v129 = _mm_set1_epi16(129);
    const __m128i v25 = _mm_set1_epi16(25);
    const __m128i v128 = _mm_set1_epi16(128);
    const __m128i v16 = _mm_set1_epi16(16);

    const __m128i vU_R = _mm_set1_epi16(-38);
    const __m128i vU_G = _mm_set1_epi16(-74);
    const __m128i vU_B = _mm_set1_epi16(112);
    const __m128i vV_R = _mm_set1_epi16(112);
    const __m128i vV_G = _mm_set1_epi16(-94);
    const __m128i vV_B = _mm_set1_epi16(-18);
    const __m128i v2 = _mm_set1_epi16(2);

    auto loadBgr4 = [&](const uint8_t* p, __m128i& b16, __m128i& g16, __m128i& r16) {
        __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        __m128i b32 = _mm_and_si128(px, vMaskFF);
        __m128i g32 = _mm_and_si128(_mm_srli_epi32(px, 8), vMaskFF);
        __m128i r32 = _mm_and_si128(_mm_srli_epi32(px, 16), vMaskFF);
        b16 = _mm_packs_epi32(b32, vZero);
        g16 = _mm_packs_epi32(g32, vZero);
        r16 = _mm_packs_epi32(r32, vZero);
    };

    auto calcY8 = [&](__m128i b8, __m128i g8, __m128i r8) -> __m128i {
        __m128i y = _mm_add_epi16(_mm_mullo_epi16(r8, v66), _mm_mullo_epi16(g8, v129));
        y = _mm_add_epi16(y, _mm_mullo_epi16(b8, v25));
        y = _mm_add_epi16(_mm_srli_epi16(_mm_add_epi16(y, v128), 8), v16);
        return _mm_packus_epi16(y, vZero);
    };

    for (int y = 0; y < h; y += 2) {
        const uint8_t* r0 = bgra + static_cast<size_t>(y) * stride;
        const uint8_t* r1 = r0 + stride;
        uint8_t* dstY0 = yPlane + static_cast<size_t>(y) * static_cast<size_t>(w);
        uint8_t* dstY1 = dstY0 + static_cast<size_t>(w);
        uint8_t* dstUV = uvPlane + static_cast<size_t>(y / 2) * static_cast<size_t>(w);

        int x = 0;
        for (; x + 8 <= w; x += 8) {
            const uint8_t* p0 = r0 + static_cast<size_t>(x) * 4;
            const uint8_t* p1 = r1 + static_cast<size_t>(x) * 4;

            __m128i b0a, g0a, r0a, b0b, g0b, r0b;
            __m128i b1a, g1a, r1a, b1b, g1b, r1b;
            loadBgr4(p0,      b0a, g0a, r0a);
            loadBgr4(p0 + 16, b0b, g0b, r0b);
            loadBgr4(p1,      b1a, g1a, r1a);
            loadBgr4(p1 + 16, b1b, g1b, r1b);

            __m128i b0_8 = _mm_unpacklo_epi64(b0a, b0b);
            __m128i g0_8 = _mm_unpacklo_epi64(g0a, g0b);
            __m128i r0_8 = _mm_unpacklo_epi64(r0a, r0b);
            __m128i b1_8 = _mm_unpacklo_epi64(b1a, b1b);
            __m128i g1_8 = _mm_unpacklo_epi64(g1a, g1b);
            __m128i r1_8 = _mm_unpacklo_epi64(r1a, r1b);

            _mm_storel_epi64(reinterpret_cast<__m128i*>(dstY0 + x), calcY8(b0_8, g0_8, r0_8));
            _mm_storel_epi64(reinterpret_cast<__m128i*>(dstY1 + x), calcY8(b1_8, g1_8, r1_8));

            // 2x2 块均值：先纵向相加，再横向相邻成对相加 -> 4 组 UV
            __m128i bs = _mm_add_epi16(b0_8, b1_8);
            __m128i gs = _mm_add_epi16(g0_8, g1_8);
            __m128i rs = _mm_add_epi16(r0_8, r1_8);
            __m128i bAvg = _mm_srli_epi16(_mm_add_epi16(_mm_packs_epi32(_mm_madd_epi16(bs, _mm_set1_epi16(1)), vZero), v2), 2);
            __m128i gAvg = _mm_srli_epi16(_mm_add_epi16(_mm_packs_epi32(_mm_madd_epi16(gs, _mm_set1_epi16(1)), vZero), v2), 2);
            __m128i rAvg = _mm_srli_epi16(_mm_add_epi16(_mm_packs_epi32(_mm_madd_epi16(rs, _mm_set1_epi16(1)), vZero), v2), 2);

            __m128i u = _mm_add_epi16(_mm_mullo_epi16(rAvg, vU_R), _mm_mullo_epi16(gAvg, vU_G));
            u = _mm_add_epi16(u, _mm_mullo_epi16(bAvg, vU_B));
            u = _mm_add_epi16(_mm_srai_epi16(_mm_add_epi16(u, v128), 8), v128);

            __m128i v = _mm_add_epi16(_mm_mullo_epi16(rAvg, vV_R), _mm_mullo_epi16(gAvg, vV_G));
            v = _mm_add_epi16(v, _mm_mullo_epi16(bAvg, vV_B));
            v = _mm_add_epi16(_mm_srai_epi16(_mm_add_epi16(v, v128), 8), v128);

            __m128i u8 = _mm_packus_epi16(u, vZero);
            __m128i v8 = _mm_packus_epi16(v, vZero);
            __m128i uvInterleaved = _mm_unpacklo_epi8(u8, v8); // u0 v0 u1 v1 u2 v2 u3 v3
            _mm_storel_epi64(reinterpret_cast<__m128i*>(dstUV + x), uvInterleaved);
        }

        // 尾部不足 8 像素标量处理
        for (; x < w; x += 2) {
            const size_t o0 = static_cast<size_t>(x) * 4;
            const size_t o1 = o0 + 4;
            auto yOf = [](const uint8_t* p) -> uint8_t {
                int yv = ((66 * int(p[2]) + 129 * int(p[1]) + 25 * int(p[0]) + 128) >> 8) + 16;
                return static_cast<uint8_t>(std::clamp(yv, 0, 255));
            };
            dstY0[x]     = yOf(r0 + o0);
            dstY0[x + 1] = yOf(r0 + o1);
            dstY1[x]     = yOf(r1 + o0);
            dstY1[x + 1] = yOf(r1 + o1);

            const int b = (int(r0[o0 + 0]) + int(r0[o1 + 0]) + int(r1[o0 + 0]) + int(r1[o1 + 0]) + 2) >> 2;
            const int g = (int(r0[o0 + 1]) + int(r0[o1 + 1]) + int(r1[o0 + 1]) + int(r1[o1 + 1]) + 2) >> 2;
            const int r = (int(r0[o0 + 2]) + int(r0[o1 + 2]) + int(r1[o0 + 2]) + int(r1[o1 + 2]) + 2) >> 2;
            int uv = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            int vv = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            dstUV[x + 0] = static_cast<uint8_t>(std::clamp(uv, 0, 255));
            dstUV[x + 1] = static_cast<uint8_t>(std::clamp(vv, 0, 255));
        }
    }
}

int runRecordSelfTestCli() {
    // 1) 验证 Trim + 中间 Cut + 加速/减速段组合时间轴映射
    {
        VideoEditProject proj;
        proj.sourceDurationMs = 10000;
        proj.trimStartMs = 1000;
        proj.trimEndMs = 9000;
        proj.cutRanges.push_back(TimeRange{ 3000, 5000 }); // 挖掉中间 2000ms -> 剩 [1000,3000](2000ms) + [5000,9000](4000ms)
        proj.speeds.push_back(SpeedRegion{ 5000, 7000, 2.0f }); // [5000,7000] 2x 加速 -> 输出 1000ms
        proj.speeds.push_back(SpeedRegion{ 7000, 9000, 0.5f }); // [7000,9000] 0.5x 减速 -> 输出 4000ms

        auto segs = buildTimelineSegments(proj);
        // 期望总输出时长 = 2000 + 1000 + 4000 = 7000ms
        if (computeOutputDurationMs(segs) != 7000) return 10;

        int64_t srcMs = 0;
        float spd = 1.0f;
        if (!mapOutputMsToSourceMs(segs, 2500, srcMs, &spd)) return 11; // 落入 2x 段中点 -> src=6000
        if (std::abs(srcMs - 6000) > 2 || std::fabs(spd - 2.0f) > 0.01f) return 12;
        if (!mapOutputMsToSourceMs(segs, 5000, srcMs, &spd)) return 13; // 落入 0.5x 段中点 -> src=8000
        if (std::abs(srcMs - 8000) > 2 || std::fabs(spd - 0.5f) > 0.01f) return 14;
    }

    // 2) 验证弹簧曲线收敛 + Crop 叠加 Zoom 严格不越界
    {
        if (sampleZoomSpring(0.0f) != 0.0f || sampleZoomSpring(1.0f) != 1.0f) return 20;
        if (sampleZoomSpring(0.5f) <= 0.4f || sampleZoomSpring(0.5f) >= 0.99f) return 21;

        VideoEditProject proj;
        proj.sourceDurationMs = 5000;
        proj.crop = CropRectNorm{ 0.1f, 0.1f, 0.9f, 0.9f };
        proj.zooms.push_back(ZoomRegion{ 1000, 4000, 2.0f, 0.02f, 0.02f, false }); // 角落极限焦点
        CameraViewRect cam = evaluateCameraAtSourceMs(proj, 2500);
        if (std::fabs(cam.scale - 2.0f) > 0.01f) return 22;
        // 必须被夹紧在 crop [0.1, 0.9] 内，宽高应为 0.8 / 2 = 0.4
        if (cam.srcLeft < 0.099f || cam.srcTop < 0.099f) return 23;
        if (std::fabs((cam.srcRight - cam.srcLeft) - 0.4f) > 0.01f) return 24;
    }

    // 3) 验证基于光标点击聚类 + 停留的自动缩放建议
    {
        VideoEditProject proj;
        proj.sourceDurationMs = 12000;
        proj.trimStartMs = 0;
        proj.trimEndMs = 12000;
        // 点击簇 1：2000ms 与 2900ms 在 (0.25, 0.30) 附近（间距 < 2500ms 应合并为 1 个建议）
        proj.cursorSamples.push_back(CursorSample{ 2000, 0.24f, 0.30f, CursorEventType::LeftClick });
        proj.cursorSamples.push_back(CursorSample{ 2900, 0.26f, 0.32f, CursorEventType::LeftClick });
        // 停留簇 2：7000ms ~ 8200ms 在 (0.75, 0.70) 静止停留 1200ms
        for (int t = 7000; t <= 8200; t += 100) {
            proj.cursorSamples.push_back(CursorSample{ t, 0.75f, 0.70f, CursorEventType::Move });
        }
        auto sugg = generateAutoZoomSuggestions(proj);
        if (sugg.size() != 2) return 30;
        if (std::fabs(sugg[0].focusX - 0.25f) > 0.05f || !sugg[0].isSuggestion) return 31;
        if (std::fabs(sugg[1].focusX - 0.75f) > 0.05f || !sugg[1].isSuggestion) return 32;
    }

    // 4) 验证 WSOLA 音频变速输出长度精度
    {
        constexpr int kRate = 48000;
        std::vector<float> pcm(static_cast<size_t>(kRate) * 2, 0.0f);
        for (int i = 0; i < kRate; ++i) {
            float s = std::sin(2.0f * 3.1415926f * 440.0f * static_cast<float>(i) / static_cast<float>(kRate)) * 0.5f;
            pcm[static_cast<size_t>(i) * 2 + 0] = s;
            pcm[static_cast<size_t>(i) * 2 + 1] = s;
        }
        auto fast = timeStretchStereoPcm(pcm.data(), kRate, kRate, 2.0f);
        auto slow = timeStretchStereoPcm(pcm.data(), kRate, kRate, 0.5f);
        if (fast.size() / 2 != 24000) return 40;
        if (slow.size() / 2 != 96000) return 41;
    }

    // 5) 验证纯 C++ GIF89a 编码器输出有效文件头与结束符
    {
        wchar_t tmpDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring gifPath = std::wstring(tmpDir) + L"ygshot_self_test.gif";
        GifEncoder enc;
        if (!enc.begin(gifPath, 64, 48, true)) return 50;
        std::vector<uint8_t> frame(64u * 48u * 4u, 255);
        for (int f = 0; f < 3; ++f) {
            for (int y = 0; y < 48; ++y) {
                for (int x = 0; x < 64; ++x) {
                    size_t idx = (static_cast<size_t>(y) * 64 + x) * 4;
                    frame[idx + 0] = static_cast<uint8_t>((x * 4 + f * 40) & 0xFF);
                    frame[idx + 1] = static_cast<uint8_t>((y * 5) & 0xFF);
                    frame[idx + 2] = static_cast<uint8_t>((x + y + f * 60) & 0xFF);
                    frame[idx + 3] = 255;
                }
            }
            if (!enc.addFrameBgra(frame.data(), 10)) return 51;
        }
        if (!enc.finish()) return 52;

        HANDLE hf = CreateFileW(gifPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return 53;
        LARGE_INTEGER sz{};
        GetFileSizeEx(hf, &sz);
        std::vector<uint8_t> bytes(static_cast<size_t>(std::max<LONGLONG>(0, sz.QuadPart)));
        DWORD got = 0;
        ReadFile(hf, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr);
        CloseHandle(hf);
        DeleteFileW(gifPath.c_str());

        if (bytes.size() < 64 || std::memcmp(bytes.data(), "GIF89a", 6) != 0 || bytes.back() != 0x3B) {
            return 54;
        }
    }

    // 6) 真实 Media Foundation NV12 -> H.264 编码 + RGB32 解码往返校验（杜绝绿线/倒立/步长花屏）
    {
        HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        if (!mfOk) {
            if (SUCCEEDED(coHr)) CoUninitialize();
            return 60;
        }

        wchar_t tmpDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring mp4Path = std::wstring(tmpDir) + L"ygshot_mf_roundtrip_test.mp4";
        DeleteFileW(mp4Path.c_str());

        constexpr int TW = 320, TH = 240, TFPS = 30;
        std::vector<uint8_t> srcBgra(static_cast<size_t>(TW) * TH * 4, 255);
        for (int y = 0; y < TH; ++y) {
            for (int x = 0; x < TW; ++x) {
                uint8_t* p = srcBgra.data() + (static_cast<size_t>(y) * TW + x) * 4;
                if (y < TH / 2 && x < TW / 2)      { p[0] = 20;  p[1] = 20;  p[2] = 235; } // 左上红
                else if (y < TH / 2 && x >= TW / 2){ p[0] = 20;  p[1] = 220; p[2] = 20;  } // 右上绿
                else if (y >= TH / 2 && x < TW / 2){ p[0] = 235; p[1] = 30;  p[2] = 20;  } // 左下蓝
                else                               { p[0] = 240; p[1] = 240; p[2] = 240; } // 右下白
                p[3] = 255;
            }
        }
        std::vector<uint8_t> nv12(static_cast<size_t>(TW) * TH * 3 / 2);
        convertBgraTopDownToNv12(srcBgra.data(), TW, TH, nv12.data());

        int testErr = 0;
        {
            ComPtr<IMFSinkWriter> w;
            DWORD vs = 0;
            if (FAILED(MFCreateSinkWriterFromURL(mp4Path.c_str(), nullptr, nullptr, w.GetAddressOf())) || !w) {
                testErr = 61;
            } else {
                ComPtr<IMFMediaType> ov, iv;
                MFCreateMediaType(ov.GetAddressOf());
                ov->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                ov->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
                ov->SetUINT32(MF_MT_AVG_BITRATE, 2000000);
                ov->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                MFSetAttributeSize(ov.Get(), MF_MT_FRAME_SIZE, TW, TH);
                MFSetAttributeRatio(ov.Get(), MF_MT_FRAME_RATE, TFPS, 1);
                MFSetAttributeRatio(ov.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
                w->AddStream(ov.Get(), &vs);

                MFCreateMediaType(iv.GetAddressOf());
                iv->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                iv->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                iv->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                iv->SetUINT32(MF_MT_DEFAULT_STRIDE, TW);
                MFSetAttributeSize(iv.Get(), MF_MT_FRAME_SIZE, TW, TH);
                MFSetAttributeRatio(iv.Get(), MF_MT_FRAME_RATE, TFPS, 1);
                MFSetAttributeRatio(iv.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
                if (FAILED(w->SetInputMediaType(vs, iv.Get(), nullptr)) || FAILED(w->BeginWriting())) {
                    testErr = 62;
                } else {
                    const LONGLONG fDur = 10000000LL / TFPS;
                    for (int f = 0; f < 10; ++f) {
                        ComPtr<IMFMediaBuffer> b;
                        MFCreateMemoryBuffer(static_cast<DWORD>(nv12.size()), b.GetAddressOf());
                        BYTE* dst = nullptr;
                        b->Lock(&dst, nullptr, nullptr);
                        std::memcpy(dst, nv12.data(), nv12.size());
                        b->Unlock();
                        b->SetCurrentLength(static_cast<DWORD>(nv12.size()));
                        ComPtr<IMFSample> s;
                        MFCreateSample(s.GetAddressOf());
                        s->AddBuffer(b.Get());
                        s->SetSampleTime(f * fDur);
                        s->SetSampleDuration(fDur);
                        w->WriteSample(vs, s.Get());
                    }
                    if (FAILED(w->Finalize())) testErr = 63;
                }
            }
        }

        if (testErr == 0) {
            ComPtr<IMFAttributes> ra;
            MFCreateAttributes(ra.GetAddressOf(), 1);
            ra->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
            ComPtr<IMFSourceReader> r;
            if (FAILED(MFCreateSourceReaderFromURL(mp4Path.c_str(), ra.Get(), r.GetAddressOf())) || !r) {
                testErr = 64;
            } else {
                ComPtr<IMFMediaType> mt, curMt;
                MFCreateMediaType(mt.GetAddressOf());
                mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                r->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt.Get());
                r->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), curMt.GetAddressOf());
                UINT32 rawStride = static_cast<UINT32>(TW * 4);
                if (curMt) curMt->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride);
                LONG defStride = static_cast<LONG>(rawStride);

                std::vector<uint8_t> dec(static_cast<size_t>(TW) * TH * 4, 0);
                bool got = false;
                for (int f = 0; f < 6; ++f) {
                    DWORD si = 0, fl = 0; LONGLONG ts = 0;
                    ComPtr<IMFSample> s;
                    if (FAILED(r->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &si, &fl, &ts, s.GetAddressOf())) || !s) continue;
                    ComPtr<IMFMediaBuffer> b;
                    if (SUCCEEDED(s->ConvertToContiguousBuffer(b.GetAddressOf())) && b) {
                        ComPtr<IMF2DBuffer> b2d;
                        if (SUCCEEDED(b.As(&b2d)) && b2d) {
                            BYTE* scan0 = nullptr; LONG pitch = 0;
                            if (SUCCEEDED(b2d->Lock2D(&scan0, &pitch)) && scan0) {
                                for (int y = 0; y < TH; ++y) {
                                    std::memcpy(dec.data() + static_cast<size_t>(y) * TW * 4,
                                                scan0 + static_cast<ptrdiff_t>(y) * pitch,
                                                static_cast<size_t>(TW) * 4);
                                }
                                b2d->Unlock2D();
                                got = true;
                            }
                        } else {
                            BYTE* p = nullptr; DWORD ml = 0, cl = 0;
                            if (SUCCEEDED(b->Lock(&p, &ml, &cl)) && p) {
                                int absS = std::abs(defStride);
                                for (int y = 0; y < TH; ++y) {
                                    int sy = (defStride < 0) ? (TH - 1 - y) : y;
                                    std::memcpy(dec.data() + static_cast<size_t>(y) * TW * 4,
                                                p + static_cast<size_t>(sy) * static_cast<size_t>(absS),
                                                static_cast<size_t>(TW) * 4);
                                }
                                b->Unlock();
                                got = true;
                            }
                        }
                    }
                }
                if (!got) {
                    testErr = 65;
                } else {
                    // 检验 4 个象限中心色块（彻底验证无花屏、无斜绿线、无上下倒立）
                    auto checkPt = [&](int x, int y, int expR, int expG, int expB) -> bool {
                        const uint8_t* p = dec.data() + (static_cast<size_t>(y) * TW + x) * 4;
                        return std::abs(int(p[2]) - expR) < 40 &&
                               std::abs(int(p[1]) - expG) < 40 &&
                               std::abs(int(p[0]) - expB) < 40;
                    };
                    if (!checkPt(TW / 4, TH / 4, 235, 20, 20)) testErr = 66;          // 左上红
                    else if (!checkPt(TW * 3 / 4, TH / 4, 20, 220, 20)) testErr = 67; // 右上绿
                    else if (!checkPt(TW / 4, TH * 3 / 4, 20, 30, 235)) testErr = 68; // 左下蓝
                    else if (!checkPt(TW * 3 / 4, TH * 3 / 4, 240, 240, 240)) testErr = 69; // 右下白
                }
            }
        }

        DeleteFileW(mp4Path.c_str());
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        if (testErr != 0) return testErr;
    }

    // 7) 奇数源宽高经 CameraViewRect::full() 缩放到偶数目标尺寸的四象限色彩校验（杜绝聚合初始化漏字段导致竖条纹拉丝）
    {
        const int SW = 161, SH = 121, DW = 160, DH = 120;
        std::vector<uint8_t> src(static_cast<size_t>(SW) * SH * 4, 255);
        for (int y = 0; y < SH; ++y) {
            for (int x = 0; x < SW; ++x) {
                uint8_t* p = src.data() + (static_cast<size_t>(y) * SW + x) * 4;
                if (y < SH / 2 && x < SW / 2) { p[0] = 20; p[1] = 20; p[2] = 235; }
                else if (y < SH / 2)          { p[0] = 20; p[1] = 220; p[2] = 20; }
                else if (x < SW / 2)          { p[0] = 235; p[1] = 30; p[2] = 20; }
                else                          { p[0] = 240; p[1] = 240; p[2] = 240; }
            }
        }
        std::vector<uint8_t> dst(static_cast<size_t>(DW) * DH * 4, 0);
        renderCroppedZoomedFrameBgra(src.data(), SW, SH, CameraViewRect::full(), dst.data(), DW, DH);
        auto okPt = [&](int x, int y, int r, int g, int b) -> bool {
            const uint8_t* p = dst.data() + (static_cast<size_t>(y) * DW + x) * 4;
            return std::abs(int(p[2]) - r) < 10 && std::abs(int(p[1]) - g) < 10 && std::abs(int(p[0]) - b) < 10;
        };
        if (!okPt(DW / 4, DH / 4, 235, 20, 20)) return 71;
        if (!okPt(DW * 3 / 4, DH / 4, 20, 220, 20)) return 72;
        if (!okPt(DW / 4, DH * 3 / 4, 20, 30, 235)) return 73;
        if (!okPt(DW * 3 / 4, DH * 3 / 4, 240, 240, 240)) return 74;
    }

    // 8) 非 16 像素倍数宽高（334x218）真实 MP4 编码 -> MfVideoFrameReader 多时间点随机 seek 验色
    //    彻底锁死 MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED 16px 对齐步长歪斜 Bug！
    {
        HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
        if (!mfOk) {
            if (SUCCEEDED(coHr)) CoUninitialize();
            return 80;
        }

        wchar_t tmpDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring mp4Path = std::wstring(tmpDir) + L"YGShot_selftest_334x218.mp4";
        DeleteFileW(mp4Path.c_str());

        constexpr int TW = 334, TH = 218, FPS = 30;
        std::vector<uint8_t> bgra(static_cast<size_t>(TW) * TH * 4, 255);
        for (int y = 0; y < TH; ++y) {
            for (int x = 0; x < TW; ++x) {
                uint8_t* p = bgra.data() + (static_cast<size_t>(y) * TW + x) * 4;
                if (y < TH / 2 && x < TW / 2)      { p[0] = 20;  p[1] = 20;  p[2] = 235; } // 左上红
                else if (y < TH / 2)               { p[0] = 20;  p[1] = 220; p[2] = 20;  } // 右上绿
                else if (x < TW / 2)               { p[0] = 235; p[1] = 30;  p[2] = 20;  } // 左下蓝
                else                               { p[0] = 240; p[1] = 240; p[2] = 240; } // 右下白
            }
        }
        std::vector<uint8_t> nv12(static_cast<size_t>(TW) * TH * 3 / 2, 0);
        convertBgraTopDownToNv12(bgra.data(), TW, TH, nv12.data());

        int err = 0;
        {
            ComPtr<IMFSinkWriter> w;
            if (FAILED(MFCreateSinkWriterFromURL(mp4Path.c_str(), nullptr, nullptr, w.GetAddressOf())) || !w) {
                err = 81;
            } else {
                DWORD vs = 0;
                ComPtr<IMFMediaType> ov, iv;
                MFCreateMediaType(ov.GetAddressOf());
                ov->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                ov->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
                ov->SetUINT32(MF_MT_AVG_BITRATE, 2500000);
                ov->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                MFSetAttributeSize(ov.Get(), MF_MT_FRAME_SIZE, TW, TH);
                MFSetAttributeRatio(ov.Get(), MF_MT_FRAME_RATE, FPS, 1);
                MFSetAttributeRatio(ov.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

                MFCreateMediaType(iv.GetAddressOf());
                iv->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                iv->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
                iv->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                iv->SetUINT32(MF_MT_DEFAULT_STRIDE, TW);
                MFSetAttributeSize(iv.Get(), MF_MT_FRAME_SIZE, TW, TH);
                MFSetAttributeRatio(iv.Get(), MF_MT_FRAME_RATE, FPS, 1);
                MFSetAttributeRatio(iv.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

                if (FAILED(w->AddStream(ov.Get(), &vs)) || FAILED(w->SetInputMediaType(vs, iv.Get(), nullptr)) || FAILED(w->BeginWriting())) {
                    err = 82;
                } else {
                    const LONGLONG dur = 10000000LL / FPS;
                    for (int f = 0; f < 20; ++f) {
                        ComPtr<IMFMediaBuffer> mb;
                        MFCreateMemoryBuffer(static_cast<DWORD>(nv12.size()), mb.GetAddressOf());
                        BYTE* dst = nullptr;
                        if (mb && SUCCEEDED(mb->Lock(&dst, nullptr, nullptr)) && dst) {
                            std::memcpy(dst, nv12.data(), nv12.size());
                            mb->Unlock();
                            mb->SetCurrentLength(static_cast<DWORD>(nv12.size()));
                            ComPtr<IMFSample> s;
                            MFCreateSample(s.GetAddressOf());
                            if (s) {
                                s->AddBuffer(mb.Get());
                                s->SetSampleTime(static_cast<LONGLONG>(f) * dur);
                                s->SetSampleDuration(dur);
                                w->WriteSample(vs, s.Get());
                            }
                        }
                    }
                    if (FAILED(w->Finalize())) err = 83;
                }
            }
        }

        if (err == 0) {
            MfVideoFrameReader reader;
            if (!reader.open(mp4Path) || reader.width() != TW || reader.height() != TH) {
                err = 84;
            } else {
                std::vector<uint8_t> dec;
                for (int64_t tMs : { 0LL, 250LL, 500LL }) {
                    if (!reader.readFrameAt(tMs, dec) || dec.size() != static_cast<size_t>(TW) * TH * 4) {
                        err = 85;
                        break;
                    }
                    auto chk = [&](int x, int y, int r, int g, int b) -> bool {
                        const uint8_t* p = dec.data() + (static_cast<size_t>(y) * TW + x) * 4;
                        return std::abs(int(p[2]) - r) < 42 && std::abs(int(p[1]) - g) < 42 && std::abs(int(p[0]) - b) < 42;
                    };
                    // 特别检验靠近右边缘与底边缘的象限点（若行步长偏差哪怕 2 像素，下半屏边界立刻严重错位！）
                    if (!chk(TW / 4, TH / 4, 235, 20, 20) ||
                        !chk(TW * 3 / 4, TH / 4, 20, 220, 20) ||
                        !chk(TW / 4, TH * 3 / 4, 20, 30, 235) ||
                        !chk(TW * 3 / 4, TH * 3 / 4, 240, 240, 240)) {
                        err = 86;
                        break;
                    }
                }
            }
        }

        // 8.5) 验证导出专用零拷贝单调顺序解码 readFrameSequential：硬件优先+自动降级、微抖动零重解与帧 ID 复用
        if (err == 0) {
            MfVideoFrameReader seqReader;
            if (!seqReader.open(mp4Path, true) || seqReader.width() != TW || seqReader.height() != TH) {
                err = 87;
            } else {
                uint64_t id0 = 0, id1 = 0, idJitter = 0, idEnd = 0;
                const uint8_t* f0 = seqReader.readFrameSequential(0, &id0);
                const uint8_t* f1 = seqReader.readFrameSequential(66, &id1);
                // 故意制造微小时间回退抖动（66 -> 60），应零重解直接复用同一帧 ID
                const uint8_t* fJitter = seqReader.readFrameSequential(60, &idJitter);
                const uint8_t* fEnd = seqReader.readFrameSequential(500, &idEnd);
                if (!f0 || !f1 || !fJitter || !fEnd || id0 == 0 || id1 <= id0 || idJitter != id1 || idEnd <= id1) {
                    err = 88;
                } else {
                    const uint8_t* pTL = fEnd + (static_cast<size_t>(TH / 4) * TW + TW / 4) * 4;
                    const uint8_t* pBR = fEnd + (static_cast<size_t>(TH * 3 / 4) * TW + TW * 3 / 4) * 4;
                    if (std::abs(int(pTL[2]) - 235) >= 42 || std::abs(int(pBR[2]) - 240) >= 42) {
                        err = 89;
                    }
                }
            }
        }

        DeleteFileW(mp4Path.c_str());
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        if (err != 0) return err;
    }

    // 9) 验证 Recordly 运镜增强：跟随鼠标平滑滤波 + 相邻缩放直连平滑衔接不回弹 1.0x
    {
        VideoEditProject proj;
        proj.sourceDurationMs = 6000;
        proj.zoomSmoothConnect = true; // 平滑衔接是跨镜头策略，仍为项目级
        proj.cursorSamples.push_back(CursorSample{ 0, 0.2f, 0.2f, CursorEventType::Move });
        proj.cursorSamples.push_back(CursorSample{ 3000, 0.8f, 0.7f, CursorEventType::Move });
        ZoomRegion z1{ 500, 2000, 2.0f, 0.2f, 0.2f, false, true };
        ZoomRegion z2{ 2400, 4500, 2.0f, 0.8f, 0.7f, false, false };
        proj.zooms.push_back(z1);
        proj.zooms.push_back(z2);
        // 两者间隔 400ms <= 900ms，开启平滑衔接后在中点 2200ms 应保持 ~2.0x 平移而非回弹到 1.0x
        CameraViewRect midCam = evaluateCameraAtSourceMs(proj, 2200);
        if (midCam.scale < 1.85f) return 90;
        // 块外放大/块内满倍率/块外缩小验证（z1: [500, 2000], z2: [2400, 4500]）
        CameraViewRect preInCam = evaluateCameraAtSourceMs(proj, 260);   // 左外侧放大中
        if (preInCam.scale <= 1.05f || preInCam.scale >= 1.95f) return 105;
        CameraViewRect edgeInCam = evaluateCameraAtSourceMs(proj, 500);  // 刚进块左边界即满倍率
        if (std::fabs(edgeInCam.scale - 2.0f) > 0.01f) return 106;
        CameraViewRect edgeOutCam = evaluateCameraAtSourceMs(proj, 4500);// 块右边界仍为满倍率
        if (std::fabs(edgeOutCam.scale - 2.0f) > 0.01f) return 107;
        CameraViewRect postOutCam = evaluateCameraAtSourceMs(proj, 4740);// 右外侧缩小中
        if (postOutCam.scale <= 1.05f || postOutCam.scale >= 1.95f) return 108;
        CameraViewRect afterOutCam = evaluateCameraAtSourceMs(proj, 5000);// 缩小结束后回到 1.0x
        if (afterOutCam.scale > 1.01f) return 109;
        // 关闭平滑衔接后，中点 2200ms 应回到 1.0x
        proj.zoomSmoothConnect = false;
        CameraViewRect gapCam = evaluateCameraAtSourceMs(proj, 2200);
        if (gapCam.scale > 1.05f) return 91;

        // 验证 FoxRec 非线性三次贝塞尔曲线精确性与防重叠插入拦截
        float bzMid = evaluateCubicBezierY(0.5f, 0.65f, 0.0f, 0.35f, 1.0f);
        if (std::fabs(bzMid - 0.5f) > 0.01f) return 92;
        float bzEarly = evaluateCubicBezierY(0.2f, 0.65f, 0.0f, 0.35f, 1.0f);
        if (bzEarly <= 0.01f || bzEarly >= 0.2f) return 93; // 缓入段必须严格小于线性 0.2

        std::vector<TimeRange> exist{ { 1000, 3000 }, { 4000, 5000 } };
        int64_t ns = 0, ne = 0;
        if (computeNonOverlappingInsertRange(exist, 2000, 1500, 300, 0, 6000, ns, ne)) return 94; // 落在已有块内必拒绝
        if (!computeNonOverlappingInsertRange(exist, 3200, 1500, 300, 0, 6000, ns, ne)) return 95;
        if (ns != 3200 || ne != 4000) return 96; // 自动裁剪至右侧邻居边界不重叠

        // 验证自动运镜分段：4 秒内 0.7s 双击左上 + 2.5s 点击右下必须拆分成 2 个独立运镜块（绝不糊成一整条）
        {
            VideoEditProject ap;
            ap.sourceDurationMs = 4200;
            ap.trimStartMs = 0;
            ap.trimEndMs = 4200;
            ap.cursorSamples.push_back(CursorSample{ 700, 0.2f, 0.25f, CursorEventType::LeftClick });
            ap.cursorSamples.push_back(CursorSample{ 880, 0.21f, 0.26f, CursorEventType::DoubleClick });
            ap.cursorSamples.push_back(CursorSample{ 2500, 0.75f, 0.70f, CursorEventType::LeftClick });
            auto autoZ = generateAutoZoomSuggestions(ap);
            if (autoZ.size() != 2) return 102;
            if (autoZ[0].endMs >= autoZ[1].startMs) return 103;
        }

        // 9b) 轨迹闸门：阻尼弹簧采样必须因果（未来样本不影响当前）且跟手收敛
        {
            VideoEditProject sp;
            for (int t = 0; t <= 400; t += 10)
                sp.cursorSamples.push_back(CursorSample{ t, 0.2f, 0.2f, CursorEventType::Move });
            for (int t = 410; t <= 800; t += 10)
                sp.cursorSamples.push_back(CursorSample{ t, 0.8f, 0.8f, CursorEventType::Move });
            float x1 = 0, y1 = 0;
            if (!sampleSmoothedCursorAt(sp, 650, x1, y1, 0.5f)) return 104;
            VideoEditProject sp2 = sp;
            for (auto& s : sp2.cursorSamples) if (s.timeMs > 650) { s.cx = 0.95f; s.cy = 0.95f; }
            float x2 = 0, y2 = 0;
            if (!sampleSmoothedCursorAt(sp2, 650, x2, y2, 0.5f)) return 105;
            if (x1 != x2 || y1 != y2) return 106;            // 因果：未来样本零影响
            if (x1 < 0.70f) return 107;                       // 跟手：目标稳定 240ms 后接近 0.8
            float x3 = 0, y3 = 0;
            if (!sampleSmoothedCursorAt(sp, 300, x3, y3, 0.5f)) return 108;
            if (std::fabs(x3 - 0.2f) > 0.02f) return 109;     // 静止段不应漂移
        }

        // 10) 验证录中打点转运镜块 + WGC 支持性探测 + GPU 离屏合成器（含独立摄像头画中画与点击波纹）
        std::vector<ZoomMarkEvent> marks{ { 1200, 0.3f, 0.4f }, { 1500, 0.6f, 0.6f }, { 4200, 0.8f, 0.2f } };
        auto markZooms = buildZoomRegionsFromMarks(proj, marks);
        if (markZooms.size() < 2) return 97;
        for (size_t i = 1; i < markZooms.size(); ++i) {
            if (markZooms[i].startMs < markZooms[i - 1].endMs) return 98; // 绝不可重叠
        }

        std::wstring wgcReason;
        (void)isWgcWindowCaptureSupported(&wgcReason);

        GpuFrameCompositor gpu;
        if (gpu.init(320, 180)) {
            VideoEditProject gp;
            gp.sourceWidth = 320;
            gp.sourceHeight = 180;
            gp.sourceDurationMs = 2000;
            gp.trimEndMs = 2000;
            gp.showClickRipples = true;
            gp.showKeyOsd = true;
            gp.cursorSamples.push_back(CursorSample{ 100, 0.25f, 0.25f, CursorEventType::LeftClick });
            gp.keyEvents.push_back(KeystrokeEvent{ 100, L"Ctrl + C" });
            gp.camOverlay.enabled = true;
            gp.camOverlay.style = 0;
            gp.camOverlay.position = 4; // 右下角
            gp.camOverlay.sizeRatio = 0.30f;

            std::vector<uint8_t> src(320 * 180 * 4, 0);
            for (size_t i = 0; i < src.size(); i += 4) { src[i] = 20; src[i + 1] = 20; src[i + 2] = 220; src[i + 3] = 255; } // 红底
            std::vector<uint8_t> cam(160 * 120 * 4, 0);
            for (size_t i = 0; i < cam.size(); i += 4) { cam[i] = 20; cam[i + 1] = 220; cam[i + 2] = 20; cam[i + 3] = 255; } // 绿摄像头
            std::vector<uint8_t> out;
            if (!gpu.composeFrame(gp, src.data(), 320, 180, 180, cam.data(), 160, 120, out) || out.size() != 320 * 180 * 4) {
                return 99;
            }
            // 左上背景应接近红色，右下角摄像头画中画区域应明显呈现绿色
            const uint8_t* pTopLeft = out.data() + (10 * 320 + 10) * 4;
            const uint8_t* pBotRight = out.data() + (145 * 320 + 270) * 4;
            if (pTopLeft[2] < 160 || pTopLeft[1] > 80) return 100;
            if (pBotRight[1] < 160 || pBotRight[2] > 80) return 101;
        }
    }

    return 0;
}

// CLI 导出像素闸门（YGShot.exe --export-pixel-test）
// 目的：后续任何"导出提速"若动了像素/色彩，必须在编译阶段被这里拦住，而不是靠人工肉眼比对。
// 覆盖导出共用的三处：convertBgraTopDownToNv12 的 601 系数、H.264/NV12 编码配置、MfVideoFrameReader。
// 边界：不直接调用 VideoEditorWindow::exportWorker（窗口私有成员，端到端化需大重构，本轮不做）。
int runExportPixelTestCli() {
    constexpr int TW = 320, TH = 240, TFPS = 30;
    const size_t pxCount = static_cast<size_t>(TW) * TH;
    const size_t stride = static_cast<size_t>(TW) * 4;

    // 1) 高信息量测试图：上半四象限纯色（测色彩）+ 高频竖条纹（测糊）+ 灰阶（测范围）
    std::vector<uint8_t> src(pxCount * 4, 255);
    for (int y = 0; y < TH; ++y) {
        for (int x = 0; x < TW; ++x) {
            uint8_t* p = src.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
            if (y < TH / 2) {
                if (x < TW / 2) { p[0] = 20;  p[1] = 20;  p[2] = 235; }  // 红
                else            { p[0] = 20;  p[1] = 220; p[2] = 20;  }  // 绿
            } else if (y < TH * 3 / 4) {
                const uint8_t v = ((x / 2) & 1) ? 235 : 20;               // 每 2px 黑白跳变
                p[0] = p[1] = p[2] = v;
            } else {
                p[0] = p[1] = p[2] = static_cast<uint8_t>(x * 255 / (TW - 1));
            }
            p[3] = 255;
        }
    }

    // 2) 锁死 601 系数：取纯红块内部 2x2，Y/U/V 必须等于 BT.601 Studio 的定点结果。
    //    上轮"脱色"就是把这里换成 709；任何人改系数都会在这里直接 return 70。
    std::vector<uint8_t> nv12(pxCount * 3 / 2);
    convertBgraTopDownToNv12(src.data(), TW, TH, nv12.data());
    {
        const uint8_t* uv = nv12.data() + pxCount;
        const int yv = nv12[10 * TW + 10];
        const int u  = uv[5 * TW + 10];
        const int v  = uv[5 * TW + 11];
        // Y=((66R+129G+25B+128)>>8)+16=89, U=((-38R-74G+112B+128)>>8)+128=97, V=((112R-94G-18B+128)>>8)+128=222
        if (std::abs(yv - 89) > 2 || std::abs(u - 97) > 2 || std::abs(v - 222) > 2) return 70;
    }

    // 3) 与导出同款的 H.264/NV12 配置编码，再用产品读帧器解回 BGRA
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 71;
    }
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    const std::wstring mp4 = std::wstring(tmpDir) + L"ygshot_export_pixel_test.mp4";
    DeleteFileW(mp4.c_str());

    int err = 0;
    {
        ComPtr<IMFSinkWriter> w;
        DWORD vs = 0;
        if (FAILED(MFCreateSinkWriterFromURL(mp4.c_str(), nullptr, nullptr, w.GetAddressOf())) || !w) {
            err = 72;
        } else {
            ComPtr<IMFMediaType> ov, iv;
            MFCreateMediaType(ov.GetAddressOf());
            ov->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            ov->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            ov->SetUINT32(MF_MT_AVG_BITRATE, 2000000);
            ov->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(ov.Get(), MF_MT_FRAME_SIZE, TW, TH);
            MFSetAttributeRatio(ov.Get(), MF_MT_FRAME_RATE, TFPS, 1);
            MFSetAttributeRatio(ov.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            MFCreateMediaType(iv.GetAddressOf());
            iv->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            iv->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            iv->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            iv->SetUINT32(MF_MT_DEFAULT_STRIDE, TW);
            MFSetAttributeSize(iv.Get(), MF_MT_FRAME_SIZE, TW, TH);
            MFSetAttributeRatio(iv.Get(), MF_MT_FRAME_RATE, TFPS, 1);
            MFSetAttributeRatio(iv.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (FAILED(w->AddStream(ov.Get(), &vs)) ||
                FAILED(w->SetInputMediaType(vs, iv.Get(), nullptr)) ||
                FAILED(w->BeginWriting())) {
                err = 73;
            } else {
                const LONGLONG fDur = 10000000LL / TFPS;
                for (int f = 0; f < 10; ++f) {
                    ComPtr<IMFMediaBuffer> b;
                    MFCreateMemoryBuffer(static_cast<DWORD>(nv12.size()), b.GetAddressOf());
                    BYTE* dst = nullptr;
                    b->Lock(&dst, nullptr, nullptr);
                    std::memcpy(dst, nv12.data(), nv12.size());
                    b->Unlock();
                    b->SetCurrentLength(static_cast<DWORD>(nv12.size()));
                    ComPtr<IMFSample> s;
                    MFCreateSample(s.GetAddressOf());
                    s->AddBuffer(b.Get());
                    s->SetSampleTime(f * fDur);
                    s->SetSampleDuration(fDur);
                    w->WriteSample(vs, s.Get());
                }
                if (FAILED(w->Finalize())) err = 74;
            }
        }
    }

    std::vector<uint8_t> dec;
    if (err == 0) {
        MfVideoFrameReader reader;
        if (!reader.open(mp4, false) || reader.width() != TW || reader.height() != TH) err = 75;
        else if (!reader.readFrameAt(0, dec) || dec.size() != pxCount * 4) err = 76;
        reader.close();
    }
    DeleteFileW(mp4.c_str());
    MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    if (err) return err;

    // 4) 保真度：全帧平均通道差 + 高频区细节保留率
    auto meanAbs = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) -> double {
        double s = 0;
        for (size_t i = 0; i < pxCount; ++i) {
            const uint8_t* p = a.data() + i * 4;
            const uint8_t* q = b.data() + i * 4;
            s += std::abs(int(p[0]) - int(q[0])) + std::abs(int(p[1]) - int(q[1])) + std::abs(int(p[2]) - int(q[2]));
        }
        return s / (static_cast<double>(pxCount) * 3.0);
    };
    auto detail = [&](const std::vector<uint8_t>& a) -> double {
        double s = 0; int n = 0;
        for (int y = TH / 2; y < TH * 3 / 4; ++y) {
            for (int x = 1; x < TW; ++x) {
                const uint8_t* p = a.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
                s += std::abs(int(p[1]) - int(p[-3]));   // 前一像素 G
                ++n;
            }
        }
        return n ? s / n : 0.0;
    };
    const double good = meanAbs(src, dec);
    const double ratio = detail(src) > 0.01 ? detail(dec) / detail(src) : 0.0;
    if (good > 25.0) return 77;      // 编码链路整体偏色/花屏
    if (ratio < 0.40) return 78;     // 高频细节被抹掉（降质/降码率/降质量预设）

    // 5) 负向灵敏度自检：人为注入"整体脱色"与"右半段落跳色"，证明上面的度量确实能抓到色彩事故。
    //    纯算术、不依赖硬件，跨机器结果一致。
    std::vector<uint8_t> tinted = dec;
    for (size_t i = 0; i < pxCount; ++i) {
        tinted[i * 4 + 0] = static_cast<uint8_t>(tinted[i * 4 + 0] * 0.85);
        tinted[i * 4 + 1] = static_cast<uint8_t>(tinted[i * 4 + 1] * 0.85);
        tinted[i * 4 + 2] = static_cast<uint8_t>(tinted[i * 4 + 2] * 0.85);
    }
    if (meanAbs(dec, tinted) < 8.0) return 79;          // 度量对整体脱色不灵敏 → 闸门失效

    std::vector<uint8_t> half = dec;
    for (int y = 0; y < TH; ++y)
        for (int x = TW / 2; x < TW; ++x)
            half[static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4 + 2] =
                static_cast<uint8_t>(half[static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4 + 2] * 0.80);
    if (meanAbs(dec, half) < 2.0) return 80;            // 度量对局部段落跳色不灵敏 → 闸门失效

    return 0;
}

} // namespace yg
