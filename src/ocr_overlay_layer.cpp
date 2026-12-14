#include "ocr_overlay_layer.h"
#include "lang.h"
#include <array>
#include <cmath>
#include <algorithm>
#include <unordered_map>

namespace yg {

namespace {

struct OkLab {
    float L = 0.0f, a = 0.0f, b = 0.0f;
};

OkLab rgbToOkLab(uint32_t rgb) {
    static const auto kLin = []() {
        std::array<float, 256> lut{};
        for (int i = 0; i < 256; ++i) {
            float v = static_cast<float>(i) / 255.0f;
            lut[static_cast<size_t>(i)] = (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
        }
        return lut;
    }();
    float r = kLin[(rgb >> 16) & 0xFF];
    float g = kLin[(rgb >> 8) & 0xFF];
    float b = kLin[rgb & 0xFF];
    float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    return OkLab{
        0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s,
        1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s,
        0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s
    };
}

inline float okLabDist2(const OkLab& x, const OkLab& y) {
    float dl = x.L - y.L, da = x.a - y.a, db = x.b - y.b;
    return dl * dl + da * da + db * db;
}

inline uint32_t sampleRgb(const ImageBuffer& img, int x, int y) {
    x = std::clamp(x, 0, img.width - 1);
    y = std::clamp(y, 0, img.height - 1);
    uint32_t bgra = img.pixelAt(x, y);
    return bgra & 0x00FFFFFFu;
}

struct ColorSample {
    uint32_t rgb = 0;
    OkLab lab{};
    int weight = 1;
};

// 在 OKLab 空间按感知半径聚类，找权重密度最高的主色（复刻 Snow Shot 主背景色算法）
uint32_t clusterDominantRgb(const std::vector<ColorSample>& samples, float radiusSq) {
    if (samples.empty()) return 0xFFFFFF;
    // 用 5x5x5 粗直方图先挑最多 6 个高密度种子，避免 O(N^2) 大开销
    std::unordered_map<int, std::pair<int, size_t>> bins;
    bins.reserve(64);
    for (size_t i = 0; i < samples.size(); ++i) {
        const auto& s = samples[i];
        int bl = std::clamp(static_cast<int>(s.lab.L * 16.0f), 0, 15);
        int ba = std::clamp(static_cast<int>((s.lab.a + 0.4f) * 20.0f), 0, 15);
        int bb = std::clamp(static_cast<int>((s.lab.b + 0.4f) * 20.0f), 0, 15);
        int key = (bl << 8) | (ba << 4) | bb;
        auto& entry = bins[key];
        if (entry.first == 0) entry.second = i;
        entry.first += s.weight;
    }
    std::vector<std::pair<int, size_t>> seeds;
    seeds.reserve(bins.size());
    for (const auto& kv : bins) seeds.push_back(kv.second);
    std::sort(seeds.begin(), seeds.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    const size_t maxSeeds = std::min<size_t>(6, seeds.size());

    double bestWeight = -1.0;
    uint32_t bestRgb = samples[0].rgb;
    for (size_t si = 0; si < maxSeeds; ++si) {
        const OkLab& center = samples[seeds[si].second].lab;
        double wSum = 0.0, rSum = 0.0, gSum = 0.0, bSum = 0.0;
        for (const auto& s : samples) {
            if (okLabDist2(s.lab, center) <= radiusSq) {
                double w = static_cast<double>(s.weight);
                wSum += w;
                rSum += static_cast<double>((s.rgb >> 16) & 0xFF) * w;
                gSum += static_cast<double>((s.rgb >> 8) & 0xFF) * w;
                bSum += static_cast<double>(s.rgb & 0xFF) * w;
            }
        }
        if (wSum > bestWeight) {
            bestWeight = wSum;
            uint32_t r = static_cast<uint32_t>(std::clamp(std::lround(rSum / wSum), 0L, 255L));
            uint32_t g = static_cast<uint32_t>(std::clamp(std::lround(gSum / wSum), 0L, 255L));
            uint32_t b = static_cast<uint32_t>(std::clamp(std::lround(bSum / wSum), 0L, 255L));
            bestRgb = (r << 16) | (g << 8) | b;
        }
    }
    return bestRgb;
}

uint32_t estimateBlockBackground(const ImageBuffer& img, const OcrOverlayLayer::Block& blk) {
    if (img.empty()) return 0xFFFFFF;
    std::vector<ColorSample> samples;
    samples.reserve(256);

    auto addPt = [&](int x, int y, int weight) {
        if (x < 0 || x >= img.width || y < 0 || y >= img.height) return;
        uint32_t rgb = sampleRgb(img, x, y);
        samples.push_back(ColorSample{ rgb, rgbToOkLab(rgb), weight });
    };

    if (blk.rotated && blk.rw > 2.0f && blk.rh > 2.0f) {
        const float cs = std::cos(blk.angleRad);
        const float sn = std::sin(blk.angleRad);
        const float hw = blk.rw * 0.5f;
        const float hh = blk.rh * 0.5f;
        auto addRot = [&](float lu, float lv, int weight) {
            int x = static_cast<int>(std::lround(blk.cx + lu * cs - lv * sn));
            int y = static_cast<int>(std::lround(blk.cy + lu * sn + lv * cs));
            addPt(x, y, weight);
        };
        constexpr int kSteps = 14;
        for (float band : { 1.5f, 3.5f, 5.5f }) {
            int w = (band < 2.0f) ? 4 : ((band < 4.0f) ? 3 : 2);
            for (int i = 0; i < kSteps; ++i) {
                float t = static_cast<float>(i) / static_cast<float>(kSteps - 1);
                float u = -hw + blk.rw * t;
                float v = -hh + blk.rh * t;
                addRot(u, -hh - band, w);
                addRot(u,  hh + band, w);
                addRot(-hw - band, v, w);
                addRot( hw + band, v, w);
            }
        }
        for (int gy = 0; gy < 6; ++gy) {
            float v = -hh + blk.rh * (static_cast<float>(gy * 2 + 1) / 12.0f);
            for (int gx = 0; gx < 8; ++gx) {
                float u = -hw + blk.rw * (static_cast<float>(gx * 2 + 1) / 16.0f);
                addRot(u, v, 1);
            }
        }
        return clusterDominantRgb(samples, 0.032f * 0.032f);
    }

    // 1. 段落四边 3 条外圈带采样（高权重，忠实还原周边底色）
    const RECT& b = blk.bounds;
    const int bw = std::max<int>(1, b.right - b.left);
    const int bh = std::max<int>(1, b.bottom - b.top);
    constexpr int kSteps = 16;
    for (int band : { 1, 3, 5 }) {
        int w = (band == 1) ? 4 : ((band == 3) ? 3 : 2);
        for (int i = 0; i < kSteps; ++i) {
            int x = b.left + (bw * i) / std::max(1, kSteps - 1);
            int y = b.top + (bh * i) / std::max(1, kSteps - 1);
            addPt(x, b.top - band, w);
            addPt(x, b.bottom + band, w);
            addPt(b.left - band, y, w);
            addPt(b.right + band, y, w);
        }
    }
    // 2. 段落内部 8x8 均匀采样（文字框内背景像素通常占 65%+，进一步稳定结果）
    for (int gy = 0; gy < 8; ++gy) {
        int y = b.top + (bh * (gy * 2 + 1)) / 16;
        for (int gx = 0; gx < 8; ++gx) {
            int x = b.left + (bw * (gx * 2 + 1)) / 16;
            addPt(x, y, 1);
        }
    }
    return clusterDominantRgb(samples, 0.032f * 0.032f);
}

uint32_t estimateBlockForeground(const ImageBuffer& img, const OcrOverlayLayer::Block& blk, uint32_t bgRgb) {
    if (img.empty()) return 0x0F172A;
    const OkLab bgLab = rgbToOkLab(bgRgb);
    std::vector<ColorSample> fgSamples;
    fgSamples.reserve(256);

    auto probe = [&](int x, int y) {
        if (x < 0 || x >= img.width || y < 0 || y >= img.height) return;
        uint32_t rgb = sampleRgb(img, x, y);
        OkLab lab = rgbToOkLab(rgb);
        float d2 = okLabDist2(lab, bgLab);
        if (d2 >= 0.018f) { // 明显区分于背景的笔画像素
            int wt = std::clamp(static_cast<int>(std::sqrt(d2) * 20.0f), 1, 16);
            fgSamples.push_back(ColorSample{ rgb, lab, wt });
        }
    };

    if (blk.rotated && blk.rw > 2.0f && blk.rh > 2.0f) {
        const float cs = std::cos(blk.angleRad);
        const float sn = std::sin(blk.angleRad);
        const float hw = blk.rw * 0.5f;
        const float hh = blk.rh * 0.5f;
        int nx = std::clamp(static_cast<int>(blk.rw / 3.0f), 10, 32);
        int ny = std::clamp(static_cast<int>(blk.rh / 2.0f), 6, 16);
        for (int iy = 0; iy < ny; ++iy) {
            float v = -hh + blk.rh * (static_cast<float>(iy * 2 + 1) / static_cast<float>(ny * 2));
            for (int ix = 0; ix < nx; ++ix) {
                float u = -hw + blk.rw * (static_cast<float>(ix * 2 + 1) / static_cast<float>(nx * 2));
                int x = static_cast<int>(std::lround(blk.cx + u * cs - v * sn));
                int y = static_cast<int>(std::lround(blk.cy + u * sn + v * cs));
                probe(x, y);
            }
        }
    } else {
        for (const RECT& lr : blk.lineRects) {
            int lw = std::max<int>(1, lr.right - lr.left);
            int lh = std::max<int>(1, lr.bottom - lr.top);
            int nx = std::clamp(lw / 3, 8, 28);
            int ny = std::clamp(lh / 2, 5, 12);
            for (int iy = 0; iy < ny; ++iy) {
                int y = lr.top + (lh * (iy * 2 + 1)) / (ny * 2);
                for (int ix = 0; ix < nx; ++ix) {
                    int x = lr.left + (lw * (ix * 2 + 1)) / (nx * 2);
                    probe(x, y);
                }
            }
        }
    }
    uint32_t fgRgb = (bgLab.L > 0.55f) ? 0x0F172Au : 0xF8FAFCu;
    if (fgSamples.size() >= 3) {
        // 通用光学去 ClearType 彩边：按与背景的 OKLab 距离降序取最远离背景的前 35% 笔画核心像素聚类
        // 黑字核心天然为纯黑，蓝/红彩色文字核心天然为纯蓝/纯红，零误伤彩色正文
        std::sort(fgSamples.begin(), fgSamples.end(), [&](const ColorSample& a, const ColorSample& b) {
            return okLabDist2(a.lab, bgLab) > okLabDist2(b.lab, bgLab);
        });
        const size_t coreCount = std::min(fgSamples.size(), std::max<size_t>(8, fgSamples.size() * 35 / 100));
        std::vector<ColorSample> coreSamples(fgSamples.begin(), fgSamples.begin() + static_cast<ptrdiff_t>(coreCount));
        uint32_t cand = clusterDominantRgb(coreSamples, 0.05f * 0.05f);
        OkLab clab = rgbToOkLab(cand);
        if (std::fabs(clab.L - bgLab.L) >= 0.22f || okLabDist2(clab, bgLab) >= 0.07f) {
            fgRgb = cand;
        }
    }
    return fgRgb;
}

void buildBlurPatch(const ImageBuffer& src, const RECT& bounds, uint32_t bgRgb,
                    ImageBuffer& outImg, RECT& outRect) {
    outImg.reset();
    outRect = {};
    if (src.empty()) return;
    int pad = 4;
    int x0 = std::clamp<int>(bounds.left - pad, 0, src.width - 1);
    int y0 = std::clamp<int>(bounds.top - pad, 0, src.height - 1);
    int x1 = std::clamp<int>(bounds.right + pad, x0 + 1, src.width);
    int y1 = std::clamp<int>(bounds.bottom + pad, y0 + 1, src.height);
    int w = x1 - x0, h = y1 - y0;
    if (w < 2 || h < 2) return;

    outImg = cropImage(src, RECT{ x0, y0, x1, y1 });
    outRect = RECT{ x0, y0, x1, y1 };
    if (outImg.empty()) return;

    int radius = std::clamp(std::min(w, h) / 4, 3, 12);
    std::vector<uint8_t> tmp(outImg.pixels.size());
    for (int iter = 0; iter < 3; ++iter) {
        for (int y = 0; y < h; ++y) {
            int sb = 0, sg = 0, sr = 0;
            int win = radius * 2 + 1;
            const uint8_t* row = outImg.pixels.data() + static_cast<size_t>(y) * w * 4;
            uint8_t* dst = tmp.data() + static_cast<size_t>(y) * w * 4;
            for (int k = -radius; k <= radius; ++k) {
                int x = std::clamp(k, 0, w - 1);
                sb += row[x * 4 + 0]; sg += row[x * 4 + 1]; sr += row[x * 4 + 2];
            }
            for (int x = 0; x < w; ++x) {
                dst[x * 4 + 0] = static_cast<uint8_t>(sb / win);
                dst[x * 4 + 1] = static_cast<uint8_t>(sg / win);
                dst[x * 4 + 2] = static_cast<uint8_t>(sr / win);
                dst[x * 4 + 3] = 255;
                int xo = std::clamp(x - radius, 0, w - 1);
                int xi = std::clamp(x + radius + 1, 0, w - 1);
                sb += row[xi * 4 + 0] - row[xo * 4 + 0];
                sg += row[xi * 4 + 1] - row[xo * 4 + 1];
                sr += row[xi * 4 + 2] - row[xo * 4 + 2];
            }
        }
        for (int x = 0; x < w; ++x) {
            int sb = 0, sg = 0, sr = 0;
            int win = radius * 2 + 1;
            for (int k = -radius; k <= radius; ++k) {
                int y = std::clamp(k, 0, h - 1);
                const uint8_t* p = tmp.data() + (static_cast<size_t>(y) * w + x) * 4;
                sb += p[0]; sg += p[1]; sr += p[2];
            }
            for (int y = 0; y < h; ++y) {
                uint8_t* d = outImg.pixels.data() + (static_cast<size_t>(y) * w + x) * 4;
                d[0] = static_cast<uint8_t>(sb / win);
                d[1] = static_cast<uint8_t>(sg / win);
                d[2] = static_cast<uint8_t>(sr / win);
                d[3] = 255;
                int yo = std::clamp(y - radius, 0, h - 1);
                int yi = std::clamp(y + radius + 1, 0, h - 1);
                const uint8_t* po = tmp.data() + (static_cast<size_t>(yo) * w + x) * 4;
                const uint8_t* pi = tmp.data() + (static_cast<size_t>(yi) * w + x) * 4;
                sb += pi[0] - po[0];
                sg += pi[1] - po[1];
                sr += pi[2] - po[2];
            }
        }
    }
    // 与主背景色做 35% 柔和混合，确保上层译文清晰锐利不花眼
    const int bgR = static_cast<int>((bgRgb >> 16) & 0xFF);
    const int bgG = static_cast<int>((bgRgb >> 8) & 0xFF);
    const int bgB = static_cast<int>(bgRgb & 0xFF);
    for (size_t i = 0; i + 3 < outImg.pixels.size(); i += 4) {
        outImg.pixels[i + 0] = static_cast<uint8_t>((outImg.pixels[i + 0] * 65 + bgB * 35) / 100);
        outImg.pixels[i + 1] = static_cast<uint8_t>((outImg.pixels[i + 1] * 65 + bgG * 35) / 100);
        outImg.pixels[i + 2] = static_cast<uint8_t>((outImg.pixels[i + 2] * 65 + bgR * 35) / 100);
        outImg.pixels[i + 3] = 255;
    }
}

inline bool isCjkChar(wchar_t c) {
    return (c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3000 && c <= 0x303F) || (c >= 0xFF00 && c <= 0xFFEF);
}

bool ptInRectF(POINT pt, const D2D1_RECT_F& r) {
    return pt.x >= r.left && pt.x <= r.right && pt.y >= r.top && pt.y <= r.bottom;
}

float measureLabelW(IDWriteTextFormat* fmt, const std::wstring& s) {
    if (!fmt || s.empty() || !gfx().init()) return 0.0f;
    ComPtr<IDWriteTextLayout> l;
    if (FAILED(gfx().dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, 600.0f, 40.0f, &l))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS tm{};
    l->GetMetrics(&tm);
    return tm.widthIncludingTrailingWhitespace;
}

struct BlockDrawGeom {
    D2D1_RECT_F localRect{}; // 局部坐标系中的绘制矩形（若 rotated=true 则以 center 为旋转轴）
    D2D1_POINT_2F center{};
    float w = 0.0f;
    float h = 0.0f;
    float angleRad = 0.0f;
    float angleDeg = 0.0f;
    bool rotated = false;
};

BlockDrawGeom computeBlockDrawGeom(const OcrOverlayLayer::Block& blk,
                                   const D2D1_RECT_F& targetRect,
                                   float scaleX, float scaleY) {
    BlockDrawGeom g{};
    if (blk.rotated && blk.rw > 2.0f && blk.rh > 2.0f) {
        const float cs = std::cos(blk.angleRad);
        const float sn = std::sin(blk.angleRad);
        // 兼容非等比缩放：将旋转基向量映射到目标坐标系
        const float ux = cs * scaleX;
        const float uy = sn * scaleY;
        const float vx = -sn * scaleX;
        const float vy = cs * scaleY;
        const float sU = std::hypot(ux, uy);
        const float sV = std::hypot(vx, vy);
        g.rotated = true;
        g.center = D2D1::Point2F(targetRect.left + blk.cx * scaleX, targetRect.top + blk.cy * scaleY);
        g.w = std::max(8.0f, blk.rw * sU);
        g.h = std::max(8.0f, blk.rh * sV);
        g.angleRad = std::atan2(uy, ux);
        g.angleDeg = g.angleRad * (180.0f / 3.14159265f);
        g.localRect = D2D1::RectF(g.center.x - g.w * 0.5f, g.center.y - g.h * 0.5f,
                                  g.center.x + g.w * 0.5f, g.center.y + g.h * 0.5f);
    } else {
        g.rotated = false;
        g.localRect = D2D1::RectF(
            targetRect.left + blk.bounds.left * scaleX,
            targetRect.top  + blk.bounds.top  * scaleY,
            targetRect.left + blk.bounds.right * scaleX,
            targetRect.top  + blk.bounds.bottom * scaleY);
        g.w = std::max(8.0f, g.localRect.right - g.localRect.left);
        g.h = std::max(8.0f, g.localRect.bottom - g.localRect.top);
        g.center = D2D1::Point2F(0.5f * (g.localRect.left + g.localRect.right),
                                 0.5f * (g.localRect.top + g.localRect.bottom));
    }
    return g;
}

D2D1_POINT_2F screenPtToBlockLocal(POINT pt, const BlockDrawGeom& g) {
    if (!g.rotated) {
        return D2D1::Point2F(static_cast<float>(pt.x) - g.localRect.left,
                             static_cast<float>(pt.y) - g.localRect.top);
    }
    float dx = static_cast<float>(pt.x) - g.center.x;
    float dy = static_cast<float>(pt.y) - g.center.y;
    float cs = std::cos(-g.angleRad);
    float sn = std::sin(-g.angleRad);
    float rx = dx * cs - dy * sn;
    float ry = dx * sn + dy * cs;
    return D2D1::Point2F(rx + g.w * 0.5f, ry + g.h * 0.5f);
}

} // namespace

std::vector<std::wstring> OcrOverlayLayer::buildParagraphTexts(const OcrResult& ocr) {
    std::vector<std::wstring> out;
    if (ocr.lines.empty()) return out;
    std::unordered_map<int, size_t> paraToIdx;
    for (const auto& ln : ocr.lines) {
        if (ln.text.empty()) continue;
        auto it = paraToIdx.find(ln.paragraphId);
        if (it == paraToIdx.end()) {
            size_t idx = out.size();
            paraToIdx[ln.paragraphId] = idx;
            out.push_back(ln.text);
        } else {
            std::wstring& dst = out[it->second];
            if (!dst.empty() && !(isCjkChar(dst.back()) && isCjkChar(ln.text.front()))) {
                dst.push_back(L' ');
            }
            dst += ln.text;
        }
    }
    return out;
}

void OcrOverlayLayer::clear() {
    active_ = false;
    isTranslateMode_ = false;
    showTranslation_ = false;
    selecting_ = false;
    anchorBlock_ = caretBlock_ = hoverBlock_ = -1;
    anchorPos_ = caretPos_ = 0;
    blocks_.clear();
    barBtns_.clear();
    barRect_ = {};
    hoverBarBtn_ = downBarBtn_ = -1;
    lastOcr_ = {};
}

void OcrOverlayLayer::loadResult(const ImageBuffer& cropImg, const OcrResult& ocr,
                                 const std::vector<std::wstring>* translatedParagraphs,
                                 bool isTranslateMode) {
    clear();
    if (cropImg.empty() || ocr.lines.empty()) return;

    imgW_ = cropImg.width;
    imgH_ = cropImg.height;
    lastOcr_ = ocr;
    isTranslateMode_ = isTranslateMode;
    showTranslation_ = isTranslateMode && translatedParagraphs && !translatedParagraphs->empty();

    struct GroupLines {
        std::vector<const OcrLine*> items;
    };
    std::vector<GroupLines> groups;

    if (!isTranslateMode) {
        // 纯 OCR 模式：按每条检测行 1:1 独立建块，完美保持倾斜角与精准贴合，绝不产生大面积水平框重叠
        groups.reserve(ocr.lines.size());
        blocks_.reserve(ocr.lines.size());
        for (const auto& ln : ocr.lines) {
            if (ln.text.empty()) continue;
            Block blk;
            blk.paragraphId = ln.paragraphId;
            blk.bounds = ln.rc;
            blk.lineRects.push_back(ln.rc);
            blk.sourceText = ln.text;
            blocks_.push_back(std::move(blk));
            groups.push_back(GroupLines{ { &ln } });
        }
    } else {
        // 翻译模式：按 paragraphId 与 translatedParagraphs 1:1 对应聚合成自然段
        std::unordered_map<int, size_t> paraToIdx;
        for (const auto& ln : ocr.lines) {
            if (ln.text.empty()) continue;
            auto it = paraToIdx.find(ln.paragraphId);
            if (it == paraToIdx.end()) {
                size_t idx = blocks_.size();
                paraToIdx[ln.paragraphId] = idx;
                Block blk;
                blk.paragraphId = ln.paragraphId;
                blk.bounds = ln.rc;
                blk.lineRects.push_back(ln.rc);
                blk.sourceText = ln.text;
                blocks_.push_back(std::move(blk));
                groups.push_back(GroupLines{ { &ln } });
            } else {
                Block& blk = blocks_[it->second];
                blk.bounds.left   = std::min(blk.bounds.left, ln.rc.left);
                blk.bounds.top    = std::min(blk.bounds.top, ln.rc.top);
                blk.bounds.right  = std::max(blk.bounds.right, ln.rc.right);
                blk.bounds.bottom = std::max(blk.bounds.bottom, ln.rc.bottom);
                blk.lineRects.push_back(ln.rc);
                groups[it->second].items.push_back(&ln);
                if (!blk.sourceText.empty() && !(isCjkChar(blk.sourceText.back()) && isCjkChar(ln.text.front()))) {
                    blk.sourceText.push_back(L' ');
                }
                blk.sourceText += ln.text;
            }
        }
    }

    for (size_t i = 0; i < blocks_.size(); ++i) {
        auto& blk = blocks_[i];
        const auto& grp = groups[i].items;

        // 计算该块的中位真实行高与紧贴旋转外包框（OBB）
        std::vector<float> hs;
        std::vector<float> rotAngles;
        hs.reserve(grp.size());
        rotAngles.reserve(grp.size());
        for (const OcrLine* ln : grp) {
            float lh = (ln->rotated && ln->rh > 2.0f)
                ? ln->rh
                : static_cast<float>(std::max<int>(6, ln->rc.bottom - ln->rc.top));
            hs.push_back(lh);
            if (ln->rotated && std::fabs(ln->angleRad) > 0.035f) {
                rotAngles.push_back(ln->angleRad);
            }
        }
        if (!hs.empty()) {
            std::nth_element(hs.begin(), hs.begin() + hs.size() / 2, hs.end());
            blk.medianLineH = std::max(6.0f, hs[hs.size() / 2]);
        }

        if (!rotAngles.empty()) {
            std::nth_element(rotAngles.begin(), rotAngles.begin() + rotAngles.size() / 2, rotAngles.end());
            float ang = rotAngles[rotAngles.size() / 2];
            if (grp.size() == 1 && grp[0]->rotated) {
                blk.rotated = true;
                blk.cx = grp[0]->cx;
                blk.cy = grp[0]->cy;
                blk.rw = grp[0]->rw;
                blk.rh = grp[0]->rh;
                blk.angleRad = grp[0]->angleRad;
            } else {
                // 多行倾斜段落：在旋转坐标系 (u, v) 中求紧贴最小外包框，杜绝大水平框重叠
                float cs = std::cos(ang), sn = std::sin(ang);
                float minU = 1e30f, maxU = -1e30f, minV = 1e30f, maxV = -1e30f;
                for (const OcrLine* ln : grp) {
                    float lcx = ln->rotated ? ln->cx : 0.5f * static_cast<float>(ln->rc.left + ln->rc.right);
                    float lcy = ln->rotated ? ln->cy : 0.5f * static_cast<float>(ln->rc.top + ln->rc.bottom);
                    float lhw = 0.5f * (ln->rotated ? ln->rw : static_cast<float>(ln->rc.right - ln->rc.left));
                    float lhh = 0.5f * (ln->rotated ? ln->rh : static_cast<float>(ln->rc.bottom - ln->rc.top));
                    float lcs = ln->rotated ? std::cos(ln->angleRad) : 1.0f;
                    float lsn = ln->rotated ? std::sin(ln->angleRad) : 0.0f;
                    for (float sx : { -1.0f, 1.0f }) {
                        for (float sy : { -1.0f, 1.0f }) {
                            float px = lcx + sx * lhw * lcs - sy * lhh * lsn;
                            float py = lcy + sx * lhw * lsn + sy * lhh * lcs;
                            float pu = px * cs + py * sn;
                            float pv = -px * sn + py * cs;
                            if (pu < minU) minU = pu;
                            if (pu > maxU) maxU = pu;
                            if (pv < minV) minV = pv;
                            if (pv > maxV) maxV = pv;
                        }
                    }
                }
                float midU = 0.5f * (minU + maxU);
                float midV = 0.5f * (minV + maxV);
                blk.rotated = true;
                blk.cx = midU * cs - midV * sn;
                blk.cy = midU * sn + midV * cs;
                blk.rw = std::max(8.0f, maxU - minU);
                blk.rh = std::max(8.0f, maxV - minV);
                blk.angleRad = ang;
            }
        }

        if (translatedParagraphs && i < translatedParagraphs->size()) {
            blk.translatedText = (*translatedParagraphs)[i];
        }
    }

    // 参考 Snow Shot alignSmallTilts：整页倾角投票与平滑
    // - 水平主导页（|angle| <= 4.3° 占绝大多数）：将微小抖动块自动拉平为 0°，画面端正笔直
    // - 明显斜拍页（如手机拍屏 12°）：将相近倾斜角（±4.5° 内）对齐到整页中位倾角，视觉平行齐整
    {
        int horizCount = 0;
        std::vector<float> tiltedAngles;
        tiltedAngles.reserve(blocks_.size());
        for (const auto& blk : blocks_) {
            if (!blk.rotated || std::fabs(blk.angleRad) <= 0.075f) {
                ++horizCount;
            } else {
                tiltedAngles.push_back(blk.angleRad);
            }
        }
        const bool pageMostlyHoriz = (horizCount * 3 >= static_cast<int>(blocks_.size()) * 2);
        if (pageMostlyHoriz) {
            for (auto& blk : blocks_) {
                if (blk.rotated && std::fabs(blk.angleRad) <= 0.087f) { // <= 5° 自动拉平
                    blk.rotated = false;
                    blk.angleRad = 0.0f;
                }
            }
        } else if (tiltedAngles.size() >= 2) {
            std::nth_element(tiltedAngles.begin(), tiltedAngles.begin() + tiltedAngles.size() / 2, tiltedAngles.end());
            const float medAng = tiltedAngles[tiltedAngles.size() / 2];
            for (auto& blk : blocks_) {
                if (blk.rotated && std::fabs(blk.angleRad - medAng) <= 0.08f) {
                    blk.angleRad = medAng;
                }
            }
        }
    }

    for (auto& blk : blocks_) {
        blk.bgRgb = estimateBlockBackground(cropImg, blk);
        blk.fgRgb = estimateBlockForeground(cropImg, blk, blk.bgRgb);
        if (!blk.rotated) {
            buildBlurPatch(cropImg, blk.bounds, blk.bgRgb, blk.blurImg, blk.blurRect);
        }
    }
    active_ = !blocks_.empty();
}

bool OcrOverlayLayer::isTranslationOverlayClean(float scaleX, float scaleY) const {
    if (!active_ || !isTranslateMode_ || !showTranslation_ || blocks_.empty()) return true;
    if (scaleX <= 1e-4f || scaleY <= 1e-4f) return false;

    const size_t n = blocks_.size();
    int totalTrans = 0;
    int overflowCnt = 0;
    int tinyLongCnt = 0;
    int vertCnt = 0;
    int expandedTiltCnt = 0;
    std::vector<float> lineHs;
    lineHs.reserve(n);

    // 预排所有译文块并收集外包盒用于重叠度检测
    struct EvalBox {
        float l, t, r, b, area;
    };
    std::vector<EvalBox> eboxes;
    eboxes.reserve(n);

    const D2D1_RECT_F unitTarget = D2D1::RectF(0.0f, 0.0f,
                                               static_cast<float>(imgW_) * scaleX,
                                               static_cast<float>(imgH_) * scaleY);
    std::vector<float> angles;
    angles.reserve(n);

    for (size_t i = 0; i < n; ++i) {
        auto& blk = const_cast<Block&>(blocks_[i]);
        ensureBlockLayout(blk, scaleX, scaleY);
        const BlockDrawGeom g = computeBlockDrawGeom(blk, unitTarget, scaleX, scaleY);
        const std::wstring& trTxt = blk.translatedText;
        if (trTxt.empty()) continue;
        ++totalTrans;
        lineHs.push_back(blk.medianLineH * scaleY);

        if (blk.rotated && std::fabs(blk.angleRad) > 0.14f) { // > 8°
            angles.push_back(std::fabs(blk.angleRad));
            if (trTxt.size() > std::max<size_t>(8, blk.sourceText.size() * 145 / 100)) {
                ++expandedTiltCnt;
            }
        }
        // 竖排文本框（高度明显大于宽度且只有单行）
        if (blk.lineRects.size() == 1 && g.h > g.w * 1.6f && trTxt.size() >= 3) {
            ++vertCnt;
        }
        if (blk.layoutOverflow) {
            ++overflowCnt;
        }
        if (blk.cachedFontSize <= 9.0f && trTxt.size() >= 18) {
            ++tinyLongCnt;
        }
        // 用旋转块或水平块的逻辑外包区检测严重遮挡
        eboxes.push_back(EvalBox{ g.localRect.left, g.localRect.top, g.localRect.right, g.localRect.bottom,
                                  std::max(1.0f, g.w * g.h) });
    }
    if (totalTrans == 0) return false;

    // 1. 整体字号过小（中位行高 < 11px），强行覆写译文难以辨认
    if (!lineHs.empty()) {
        std::nth_element(lineHs.begin(), lineHs.begin() + lineHs.size() / 2, lineHs.end());
        if (lineHs[lineHs.size() / 2] < 11.0f) return false;
    }

    // 2. 竖排为主：横排译文硬盖竖排条效果极差
    if (vertCnt * 2 >= totalTrans) return false;

    // 3. 明显溢出截断或字号被压至不可读的块占比过高
    const int badLayoutCnt = overflowCnt + tinyLongCnt;
    if (overflowCnt >= 2 || (badLayoutCnt * 4 >= totalTrans && badLayoutCnt >= 1)) return false;

    // 4. 大角度斜拍（> 8°）且多处译文显著膨胀，覆写极易互相错位遮盖
    if (angles.size() * 2 >= static_cast<size_t>(totalTrans) && expandedTiltCnt >= 2) return false;

    // 5. 多个译文块之间发生严重面积重叠（>= 2 对交集 > 较小块 30%）
    int overlapPairs = 0;
    for (size_t i = 0; i < eboxes.size(); ++i) {
        for (size_t j = i + 1; j < eboxes.size(); ++j) {
            float ox = std::min(eboxes[i].r, eboxes[j].r) - std::max(eboxes[i].l, eboxes[j].l);
            float oy = std::min(eboxes[i].b, eboxes[j].b) - std::max(eboxes[i].t, eboxes[j].t);
            if (ox > 0.0f && oy > 0.0f) {
                float inter = ox * oy;
                float minA = std::min(eboxes[i].area, eboxes[j].area);
                if (inter > minA * 0.30f) {
                    if (++overlapPairs >= 2) return false;
                }
            }
        }
    }
    return true;
}

bool OcrOverlayLayer::hasSelection() const {
    if (anchorBlock_ < 0 || caretBlock_ < 0) return false;
    return anchorBlock_ != caretBlock_ || anchorPos_ != caretPos_;
}

const std::wstring& OcrOverlayLayer::blockDisplayText(const Block& blk) const {
    if (showingTranslation() && !blk.translatedText.empty()) return blk.translatedText;
    return blk.sourceText;
}

void OcrOverlayLayer::ensureBlockLayout(Block& blk, float scaleX, float scaleY) const {
    if (!gfx().init()) return;
    const std::wstring& txt = blockDisplayText(blk);
    const D2D1_RECT_F unitTarget = D2D1::RectF(0.0f, 0.0f, static_cast<float>(imgW_) * scaleX,
                                               static_cast<float>(imgH_) * scaleY);
    const BlockDrawGeom g = computeBlockDrawGeom(blk, unitTarget, scaleX, scaleY);
    const float w = g.w;
    const float h = g.h;
    const float lineScale = blk.rotated ? (g.h / std::max(1.0f, blk.rh)) : scaleY;

    if (blk.cachedLayout && blk.cachedText == txt &&
        std::fabs(blk.cachedW - w) < 0.5f && std::fabs(blk.cachedH - h) < 0.5f) {
        return;
    }

    const bool multiLine = (blk.lineRects.size() > 1) || (h > blk.medianLineH * lineScale * 1.45f);
    // 参考 Snow Shot Ink Bounds 思想：用中位真实行高估算墨迹对应字号（通常为行高的 0.78~0.86）
    float maxFs = std::clamp(blk.medianLineH * lineScale * 0.84f, 9.5f, 72.0f);
    float minFs = 8.0f;

    auto makeLayout = [&](float fs) -> ComPtr<IDWriteTextLayout> {
        ComPtr<IDWriteTextFormat> fmt;
        if (FAILED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                  fs, L"zh-CN", &fmt))) {
            return nullptr;
        }
        fmt->SetWordWrapping(multiLine ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        fmt->SetParagraphAlignment(multiLine ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(gfx().dwrite->CreateTextLayout(txt.c_str(), static_cast<UINT32>(txt.size()),
                                                  fmt.Get(), w, h, &layout))) {
            return nullptr;
        }
        if (multiLine && blk.lineRects.size() > 1) {
            float lineStep = std::max(fs * 1.12f, h / static_cast<float>(blk.lineRects.size()));
            if (lineStep < fs * 1.45f) {
                layout->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, lineStep, lineStep * 0.82f);
            }
        }
        return layout;
    };

    auto fitsBox = [&](IDWriteTextLayout* layout) -> bool {
        if (!layout) return false;
        DWRITE_TEXT_METRICS tm{};
        layout->GetMetrics(&tm);
        if (multiLine) {
            return tm.height <= h + 2.0f && tm.widthIncludingTrailingWhitespace <= w + 2.0f;
        }
        return tm.widthIncludingTrailingWhitespace <= w + 2.0f && tm.height <= h + 2.5f;
    };

    ComPtr<IDWriteTextLayout> bestLayout = makeLayout(maxFs);
    float bestFs = maxFs;
    if (bestLayout && !fitsBox(bestLayout.Get())) {
        // 单行译文变长时先尝试允许换行（若框高可容纳 2 行），否则二分收敛到最大适配字号
        float lo = minFs, hi = maxFs;
        for (int iter = 0; iter < 9; ++iter) {
            float mid = (lo + hi) * 0.5f;
            auto cand = makeLayout(mid);
            if (cand && fitsBox(cand.Get())) {
                bestFs = mid;
                bestLayout = cand;
                lo = mid;
            } else {
                hi = mid;
            }
        }
        if (!fitsBox(bestLayout.Get())) {
            // 极端超长单行兜底：改为允许折行再试一次
            ComPtr<IDWriteTextFormat> fmt;
            if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                         minFs, L"zh-CN", &fmt))) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ComPtr<IDWriteTextLayout> wrapL;
                if (SUCCEEDED(gfx().dwrite->CreateTextLayout(txt.c_str(), static_cast<UINT32>(txt.size()),
                                                             fmt.Get(), w, h, &wrapL))) {
                    bestLayout = wrapL;
                    bestFs = minFs;
                }
            }
        }
    }

    float sx = 1.0f, sy = 1.0f;
    bool overflow = false;
    if (bestLayout) {
        DWRITE_TEXT_METRICS tm{};
        bestLayout->GetMetrics(&tm);
        if (tm.widthIncludingTrailingWhitespace > w + 1.5f) {
            sx = std::clamp(w / tm.widthIncludingTrailingWhitespace, 0.78f, 1.0f);
            if (tm.widthIncludingTrailingWhitespace > w * 1.28f) overflow = true;
        }
        if (tm.height > h + 2.0f) {
            sy = std::clamp(h / tm.height, 0.80f, 1.0f);
            if (tm.height > h * 1.28f) overflow = true;
        }
    }

    blk.cachedLayout = bestLayout;
    blk.cachedText = txt;
    blk.cachedW = w;
    blk.cachedH = h;
    blk.cachedFontSize = bestFs;
    blk.textScaleX = sx;
    blk.textScaleY = sy;
    blk.layoutOverflow = overflow;
}

void OcrOverlayLayer::layoutBar(const D2D1_RECT_F& targetRect, float dpi) {
    if (!active_ || !gfx().init()) {
        barBtns_.clear();
        barRect_ = {};
        barCacheValid_ = false;
        return;
    }
    if (barCacheValid_ &&
        barCacheTarget_.left == targetRect.left && barCacheTarget_.top == targetRect.top &&
        barCacheTarget_.right == targetRect.right && barCacheTarget_.bottom == targetRect.bottom &&
        barCacheDpi_ == dpi && barCacheTransMode_ == isTranslateMode_ &&
        barCacheShowTrans_ == showTranslation_ && barCacheBlurFill_ == blurFill_) {
        return;
    }
    barBtns_.clear();
    barRect_ = {};
    barCacheValid_ = false;

    ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                              11.5f * dpi, L"zh-CN", &fmt))) {
        return;
    }
    barCacheTarget_ = targetRect;
    barCacheDpi_ = dpi;
    barCacheTransMode_ = isTranslateMode_;
    barCacheShowTrans_ = showTranslation_;
    barCacheBlurFill_ = blurFill_;
    barCacheValid_ = true;

    const float padX = 6.0f * dpi;
    const float btnH = 22.0f * dpi;
    const float barH = 30.0f * dpi;
    const float gap = 4.0f * dpi;

    struct Spec { BarBtnId id; std::wstring lbl; };
    std::vector<Spec> specs;
    specs.push_back({ BarBtnId::CopyAll, tr(StrId::OcrOvCopyAll) });
    if (isTranslateMode_) {
        specs.push_back({ BarBtnId::ToggleTrans, showTranslation_ ? tr(StrId::OcrOvShowSrc) : tr(StrId::OcrOvShowTrans) });
        if (showTranslation_) {
            specs.push_back({ BarBtnId::ToggleFill, blurFill_ ? tr(StrId::OcrOvFillSolid) : tr(StrId::OcrOvFillBlur) });
        }
    } else {
        specs.push_back({ BarBtnId::ToggleFill, blurFill_ ? tr(StrId::OcrOvFillSolid) : tr(StrId::OcrOvFillBlur) });
    }
    specs.push_back({ BarBtnId::ToPanel, tr(StrId::OcrOvToPanel) });
    specs.push_back({ BarBtnId::Close, L"✕" });

    float totalW = padX * 2.0f;
    std::vector<float> ws;
    ws.reserve(specs.size());
    for (size_t i = 0; i < specs.size(); ++i) {
        float w = (specs[i].id == BarBtnId::Close)
            ? (22.0f * dpi)
            : std::max(38.0f * dpi, measureLabelW(fmt.Get(), specs[i].lbl) + 14.0f * dpi);
        ws.push_back(w);
        totalW += w + (i > 0 ? gap : 0.0f);
    }

    float bx = targetRect.right - totalW - 8.0f * dpi;
    if (bx < targetRect.left + 6.0f * dpi) bx = targetRect.left + 6.0f * dpi;
    // 优先贴在选区上方（不遮挡选区内文字）；若上方空间不足则贴在选区右上角内侧
    float by = targetRect.top - barH - 6.0f * dpi;
    if (by < 4.0f * dpi) by = targetRect.top + 6.0f * dpi;

    barRect_ = D2D1::RectF(bx, by, bx + totalW, by + barH);
    float x = bx + padX;
    float iy = by + (barH - btnH) * 0.5f;
    for (size_t i = 0; i < specs.size(); ++i) {
        barBtns_.push_back(BarBtn{ specs[i].id, D2D1::RectF(x, iy, x + ws[i], iy + btnH), specs[i].lbl });
        x += ws[i] + gap;
    }
}

void OcrOverlayLayer::normalizeSel(int& b0, size_t& p0, int& b1, size_t& p1) const {
    if (anchorBlock_ < caretBlock_ || (anchorBlock_ == caretBlock_ && anchorPos_ <= caretPos_)) {
        b0 = anchorBlock_; p0 = anchorPos_;
        b1 = caretBlock_;  p1 = caretPos_;
    } else {
        b0 = caretBlock_;  p0 = caretPos_;
        b1 = anchorBlock_; p1 = anchorPos_;
    }
}

void OcrOverlayLayer::render(ID2D1RenderTarget* rt, const D2D1_RECT_F& targetRect, float dpi) {
    if (!active_ || !rt || imgW_ <= 0 || imgH_ <= 0) return;
    const float scaleX = (targetRect.right - targetRect.left) / static_cast<float>(imgW_);
    const float scaleY = (targetRect.bottom - targetRect.top) / static_cast<float>(imgH_);
    if (scaleX <= 1e-4f || scaleY <= 1e-4f) return;

    layoutBar(targetRect, dpi);

    rt->PushAxisAlignedClip(targetRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    int sb0 = -1, sb1 = -1;
    size_t sp0 = 0, sp1 = 0;
    const bool hasSel = hasSelection();
    if (hasSel) normalizeSel(sb0, sp0, sb1, sp1);

    // 无论纯 OCR 模式还是翻译译文态，默认直接把清晰文字覆写在原图对应位置（彻底消除空心蓝框）；
    // 仅在翻译模式下用户主动点「原文」对照原图时才透出原图。
    const bool renderTextCards = !isTranslateMode_ || showTranslation_;

    ComPtr<ID2D1SolidColorBrush> selBgBr, hovBdBr, dimBr;
    rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.38f), &selBgBr);
    rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.72f), &hovBdBr);
    if (renderTextCards && SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.12f), &dimBr))) {
        rt->FillRectangle(targetRect, dimBr.Get());
    }

    D2D1_MATRIX_3X2_F savedTransform{};
    rt->GetTransform(&savedTransform);

    for (size_t i = 0; i < blocks_.size(); ++i) {
        auto& blk = blocks_[i];
        ensureBlockLayout(blk, scaleX, scaleY);

        const BlockDrawGeom g = computeBlockDrawGeom(blk, targetRect, scaleX, scaleY);
        const D2D1_RECT_F dstBlk = g.localRect;
        if (g.rotated) {
            rt->SetTransform(D2D1::Matrix3x2F::Rotation(g.angleDeg, g.center) * savedTransform);
        }

        const int bi = static_cast<int>(i);
        if (renderTextCards) {
            // 擦除原图杂讯（纯色主背景填充或柔和模糊底），再原色渲染清晰文本
            if (blurFill_ && !g.rotated && !blk.blurImg.empty()) {
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
                ComPtr<ID2D1Bitmap> bmp;
                if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(blk.blurImg.width, blk.blurImg.height),
                                               blk.blurImg.pixels.data(), static_cast<UINT32>(blk.blurImg.stride()),
                                               bp, &bmp))) {
                    D2D1_RECT_F bDst = D2D1::RectF(
                        targetRect.left + blk.blurRect.left * scaleX,
                        targetRect.top  + blk.blurRect.top  * scaleY,
                        targetRect.left + blk.blurRect.right * scaleX,
                        targetRect.top  + blk.blurRect.bottom * scaleY);
                    rt->DrawBitmap(bmp.Get(), bDst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                }
            } else {
                ComPtr<ID2D1SolidColorBrush> bgBr;
                const float alpha = (blurFill_ && g.rotated) ? 0.86f : 0.97f;
                if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(blk.bgRgb, alpha), &bgBr))) {
                    float expX = std::clamp(2.2f * scaleX, 1.5f, 4.5f);
                    float expY = std::clamp(1.8f * scaleY, 1.2f, 4.0f);
                    D2D1_RECT_F fillR = D2D1::RectF(dstBlk.left - expX, dstBlk.top - expY,
                                                    dstBlk.right + expX, dstBlk.bottom + expY);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(fillR, 3.0f * dpi, 3.0f * dpi), bgBr.Get());
                }
            }
        } else if (hoverBlock_ == bi && hovBdBr) {
            // 原图对照态不画满屏常驻蓝框，仅在鼠标悬停该块时显示柔和边界
            rt->DrawRoundedRectangle(D2D1::RoundedRect(dstBlk, 2.5f * dpi, 2.5f * dpi), hovBdBr.Get(), 1.2f * dpi);
        }

        // 局部文字选区高亮（支持旋转文字块逐字精准高亮）
        if (hasSel && bi >= sb0 && bi <= sb1 && blk.cachedLayout && selBgBr) {
            const std::wstring& txt = blockDisplayText(blk);
            size_t r0 = (bi == sb0) ? std::min(sp0, txt.size()) : 0;
            size_t r1 = (bi == sb1) ? std::min(sp1, txt.size()) : txt.size();
            if (r1 > r0) {
                UINT32 actual = 0;
                blk.cachedLayout->HitTestTextRange(static_cast<UINT32>(r0), static_cast<UINT32>(r1 - r0),
                                                   dstBlk.left, dstBlk.top, nullptr, 0, &actual);
                if (actual > 0) {
                    std::vector<DWRITE_HIT_TEST_METRICS> hms(actual);
                    if (SUCCEEDED(blk.cachedLayout->HitTestTextRange(static_cast<UINT32>(r0), static_cast<UINT32>(r1 - r0),
                                                                     dstBlk.left, dstBlk.top, hms.data(), actual, &actual))) {
                        for (UINT32 k = 0; k < actual; ++k) {
                            rt->FillRectangle(D2D1::RectF(hms[k].left, hms[k].top,
                                                          hms[k].left + hms[k].width, hms[k].top + hms[k].height),
                                              selBgBr.Get());
                        }
                    }
                }
            }
        }

        // 清晰渲染识别文本或译文（支持 Snow Shot 风格温和 aspectFit 防裁边，空闲态干净无蓝框）
        if (renderTextCards && blk.cachedLayout) {
            ComPtr<ID2D1SolidColorBrush> fgBr;
            if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(blk.fgRgb, 1.0f), &fgBr))) {
                const bool needFitScale = (blk.textScaleX < 0.995f || blk.textScaleY < 0.995f);
                if (needFitScale) {
                    D2D1_MATRIX_3X2_F curT{};
                    rt->GetTransform(&curT);
                    D2D1_POINT_2F anchor = D2D1::Point2F(dstBlk.left, dstBlk.top);
                    rt->SetTransform(D2D1::Matrix3x2F::Scale(blk.textScaleX, blk.textScaleY, anchor) * curT);
                    rt->DrawTextLayout(anchor, blk.cachedLayout.Get(), fgBr.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    rt->SetTransform(curT);
                } else {
                    rt->DrawTextLayout(D2D1::Point2F(dstBlk.left, dstBlk.top), blk.cachedLayout.Get(),
                                       fgBr.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
            if (hoverBlock_ == bi && hovBdBr) {
                rt->DrawRoundedRectangle(D2D1::RoundedRect(dstBlk, 2.5f * dpi, 2.5f * dpi), hovBdBr.Get(), 1.1f * dpi);
            }
        }

        if (g.rotated) {
            rt->SetTransform(savedTransform);
        }
    }

    rt->PopAxisAlignedClip();

    // 绘制轻巧悬浮操作胶囊（在裁剪区外绘，确保贴选区顶部外侧时不被截断）
    if (barRect_.right > barRect_.left) {
        ComPtr<ID2D1SolidColorBrush> barBg, barBd, btnBg, btnHov, txtBr, closeBr;
        rt->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.92f), &barBg);
        rt->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.90f), &barBd);
        rt->CreateSolidColorBrush(D2D1::ColorF(0x1E293B, 0.90f), &btnBg);
        rt->CreateSolidColorBrush(D2D1::ColorF(0x0284C7, 0.96f), &btnHov);
        rt->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &txtBr);
        rt->CreateSolidColorBrush(D2D1::ColorF(0xFCA5A5, 1.0f), &closeBr);

        if (barBg && barBd && btnBg && btnHov && txtBr && closeBr) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(barRect_, 7.0f * dpi, 7.0f * dpi), barBg.Get());
            rt->DrawRoundedRectangle(D2D1::RoundedRect(barRect_, 7.0f * dpi, 7.0f * dpi), barBd.Get(), 1.0f * dpi);

            ComPtr<IDWriteTextFormat> fmt;
            if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                         11.5f * dpi, L"zh-CN", &fmt))) {
                fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                for (size_t i = 0; i < barBtns_.size(); ++i) {
                    const auto& b = barBtns_[i];
                    bool hov = (hoverBarBtn_ == static_cast<int>(i));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(b.rc, 4.0f * dpi, 4.0f * dpi),
                                             hov ? btnHov.Get() : btnBg.Get());
                    rt->DrawTextW(b.label.c_str(), static_cast<UINT32>(b.label.size()), fmt.Get(),
                                  b.rc, (b.id == BarBtnId::Close && !hov) ? closeBr.Get() : txtBr.Get());
                }
            }
        }
    }
}

int OcrOverlayLayer::hitBarBtn(POINT pt) const {
    for (size_t i = 0; i < barBtns_.size(); ++i) {
        if (ptInRectF(pt, barBtns_[i].rc)) return static_cast<int>(i);
    }
    return -1;
}

void OcrOverlayLayer::hitTestChar(POINT pt, const D2D1_RECT_F& targetRect, int& outBlock, size_t& outPos) const {
    outBlock = -1;
    outPos = 0;
    if (!active_ || blocks_.empty() || imgW_ <= 0 || imgH_ <= 0) return;

    const float scaleX = (targetRect.right - targetRect.left) / static_cast<float>(imgW_);
    const float scaleY = (targetRect.bottom - targetRect.top) / static_cast<float>(imgH_);
    if (scaleX <= 1e-4f || scaleY <= 1e-4f) return;

    int bestIdx = -1;
    float bestDist = 1e9f;
    D2D1_POINT_2F bestLocal{};
    for (size_t i = 0; i < blocks_.size(); ++i) {
        const BlockDrawGeom g = computeBlockDrawGeom(blocks_[i], targetRect, scaleX, scaleY);
        const D2D1_POINT_2F lp = screenPtToBlockLocal(pt, g);
        float dx = (lp.x < 0.0f) ? (-lp.x) : (lp.x > g.w ? (lp.x - g.w) : 0.0f);
        float dy = (lp.y < 0.0f) ? (-lp.y) : (lp.y > g.h ? (lp.y - g.h) : 0.0f);
        float d = std::hypot(dx, dy);
        if (d < bestDist) {
            bestDist = d;
            bestIdx = static_cast<int>(i);
            bestLocal = lp;
        }
    }
    if (bestIdx < 0) return;

    auto& blk = const_cast<Block&>(blocks_[static_cast<size_t>(bestIdx)]);
    ensureBlockLayout(blk, scaleX, scaleY);
    const std::wstring& txt = blockDisplayText(blk);
    outBlock = bestIdx;
    if (!blk.cachedLayout || txt.empty()) {
        outPos = 0;
        return;
    }
    BOOL isTrail = FALSE, isInside = FALSE;
    DWRITE_HIT_TEST_METRICS htm{};
    if (SUCCEEDED(blk.cachedLayout->HitTestPoint(bestLocal.x, bestLocal.y, &isTrail, &isInside, &htm))) {
        size_t pos = htm.textPosition + (isTrail ? htm.length : 0);
        outPos = std::min(pos, txt.size());
    } else {
        outPos = txt.size();
    }
}

bool OcrOverlayLayer::hitTestPoint(POINT pt, const D2D1_RECT_F& targetRect) const {
    if (!active_) return false;
    if (barRect_.right > barRect_.left && ptInRectF(pt, barRect_)) return true;
    return ptInRectF(pt, targetRect);
}

bool OcrOverlayLayer::isCursorHand(POINT pt, const D2D1_RECT_F&) const {
    if (!active_) return false;
    return hitBarBtn(pt) >= 0;
}

bool OcrOverlayLayer::isCursorIBeam(POINT pt, const D2D1_RECT_F& targetRect) const {
    if (!active_ || imgW_ <= 0 || imgH_ <= 0) return false;
    if (barRect_.right > barRect_.left && ptInRectF(pt, barRect_)) return false;
    if (selecting_) return true;
    const float scaleX = (targetRect.right - targetRect.left) / static_cast<float>(imgW_);
    const float scaleY = (targetRect.bottom - targetRect.top) / static_cast<float>(imgH_);
    for (const auto& blk : blocks_) {
        const BlockDrawGeom g = computeBlockDrawGeom(blk, targetRect, scaleX, scaleY);
        const D2D1_POINT_2F lp = screenPtToBlockLocal(pt, g);
        if (lp.x >= -3.0f && lp.x <= g.w + 3.0f && lp.y >= -3.0f && lp.y <= g.h + 3.0f) {
            return true;
        }
    }
    return false;
}

bool OcrOverlayLayer::onLButtonDown(POINT pt, const D2D1_RECT_F& targetRect, float dpi, Action& outAction) {
    outAction = Action::None;
    if (!active_) return false;
    layoutBar(targetRect, dpi);

    int bi = hitBarBtn(pt);
    if (bi >= 0) {
        downBarBtn_ = bi;
        return true;
    }
    if (barRect_.right > barRect_.left && ptInRectF(pt, barRect_)) {
        return true;
    }
    if (!ptInRectF(pt, targetRect)) return false;

    int hitBlk = -1;
    size_t hitPos = 0;
    if (isCursorIBeam(pt, targetRect)) {
        hitTestChar(pt, targetRect, hitBlk, hitPos);
        anchorBlock_ = caretBlock_ = hitBlk;
        anchorPos_ = caretPos_ = hitPos;
        selecting_ = (hitBlk >= 0);
        return true;
    }
    // 点击空白处清除当前文字选区
    if (hasSelection()) {
        anchorBlock_ = caretBlock_ = -1;
        anchorPos_ = caretPos_ = 0;
        return true;
    }
    return false;
}

bool OcrOverlayLayer::onMouseMove(POINT pt, const D2D1_RECT_F& targetRect, float dpi) {
    if (!active_) return false;
    layoutBar(targetRect, dpi);

    if (selecting_) {
        int b = -1;
        size_t p = 0;
        hitTestChar(pt, targetRect, b, p);
        if (b >= 0) {
            caretBlock_ = b;
            caretPos_ = p;
        }
        return true;
    }
    int prevBar = hoverBarBtn_;
    hoverBarBtn_ = hitBarBtn(pt);
    int prevBlk = hoverBlock_;
    hoverBlock_ = -1;
    if (hoverBarBtn_ < 0 && imgW_ > 0 && imgH_ > 0) {
        const float scaleX = (targetRect.right - targetRect.left) / static_cast<float>(imgW_);
        const float scaleY = (targetRect.bottom - targetRect.top) / static_cast<float>(imgH_);
        for (size_t i = 0; i < blocks_.size(); ++i) {
            const BlockDrawGeom g = computeBlockDrawGeom(blocks_[i], targetRect, scaleX, scaleY);
            const D2D1_POINT_2F lp = screenPtToBlockLocal(pt, g);
            if (lp.x >= -3.0f && lp.x <= g.w + 3.0f && lp.y >= -3.0f && lp.y <= g.h + 3.0f) {
                hoverBlock_ = static_cast<int>(i);
                break;
            }
        }
    }
    return (prevBar != hoverBarBtn_ || prevBlk != hoverBlock_);
}

bool OcrOverlayLayer::onLButtonUp(POINT pt, const D2D1_RECT_F& targetRect, float dpi, HWND copyHwnd, Action& outAction) {
    outAction = Action::None;
    if (!active_) return false;
    layoutBar(targetRect, dpi);

    if (downBarBtn_ >= 0) {
        int was = downBarBtn_;
        downBarBtn_ = -1;
        int hit = hitBarBtn(pt);
        if (hit >= 0 && hit == was && hit < static_cast<int>(barBtns_.size())) {
            switch (barBtns_[static_cast<size_t>(hit)].id) {
            case BarBtnId::CopyAll: {
                std::wstring txt = selectedOrAllText();
                if (!txt.empty()) {
                    copyTextToClipboard(copyHwnd, txt);
                    outAction = Action::CopiedText;
                }
                break;
            }
            case BarBtnId::ToggleTrans:
                showTranslation_ = !showTranslation_;
                anchorBlock_ = caretBlock_ = -1;
                anchorPos_ = caretPos_ = 0;
                break;
            case BarBtnId::ToggleFill:
                blurFill_ = !blurFill_;
                break;
            case BarBtnId::ToPanel:
                outAction = Action::SwitchToPanel;
                break;
            case BarBtnId::Close:
                clear();
                outAction = Action::Closed;
                break;
            }
        }
        return true;
    }
    if (selecting_) {
        selecting_ = false;
        return true;
    }
    return false;
}

bool OcrOverlayLayer::onLButtonDblClk(POINT pt, const D2D1_RECT_F& targetRect) {
    if (!active_ || !isCursorIBeam(pt, targetRect)) return false;
    int b = -1;
    size_t p = 0;
    hitTestChar(pt, targetRect, b, p);
    if (b >= 0 && b < static_cast<int>(blocks_.size())) {
        anchorBlock_ = caretBlock_ = b;
        anchorPos_ = 0;
        caretPos_ = blockDisplayText(blocks_[static_cast<size_t>(b)]).size();
        return true;
    }
    return false;
}

bool OcrOverlayLayer::onKeyDown(WPARAM wp, bool ctrl, HWND copyHwnd, Action& outAction) {
    outAction = Action::None;
    if (!active_) return false;
    if (ctrl && wp == 'A') {
        if (!blocks_.empty()) {
            anchorBlock_ = 0;
            anchorPos_ = 0;
            caretBlock_ = static_cast<int>(blocks_.size()) - 1;
            caretPos_ = blockDisplayText(blocks_.back()).size();
            return true;
        }
    }
    if (ctrl && wp == 'C') {
        std::wstring txt = selectedOrAllText();
        if (!txt.empty()) {
            copyTextToClipboard(copyHwnd, txt);
            outAction = Action::CopiedText;
            return true;
        }
    }
    if (wp == VK_ESCAPE) {
        clear();
        outAction = Action::Closed;
        return true;
    }
    return false;
}

std::wstring OcrOverlayLayer::selectedOrAllText() const {
    if (!hasSelection()) return allText();
    int b0 = -1, b1 = -1;
    size_t p0 = 0, p1 = 0;
    normalizeSel(b0, p0, b1, p1);
    std::wstring out;
    for (int i = std::max(0, b0); i <= std::min(static_cast<int>(blocks_.size()) - 1, b1); ++i) {
        const std::wstring& txt = blockDisplayText(blocks_[static_cast<size_t>(i)]);
        size_t s0 = (i == b0) ? std::min(p0, txt.size()) : 0;
        size_t s1 = (i == b1) ? std::min(p1, txt.size()) : txt.size();
        if (s1 > s0) {
            if (!out.empty()) out += L"\r\n";
            out += txt.substr(s0, s1 - s0);
        }
    }
    return out;
}

std::wstring OcrOverlayLayer::allText() const {
    std::wstring out;
    for (const auto& blk : blocks_) {
        const std::wstring& t = blockDisplayText(blk);
        if (t.empty()) continue;
        if (!out.empty()) out += L"\r\n";
        out += t;
    }
    return out;
}

} // namespace yg
