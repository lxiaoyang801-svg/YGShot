#include "smart_erase.h"
#include <queue>
#include <cmath>
#include <cstdint>
#include <algorithm>

namespace yg {

namespace {

struct FloatRGB {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
};

inline uint32_t xorshift32(uint32_t& state) {
    uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

inline FloatRGB unpackBGRA(const uint8_t* p) {
    return FloatRGB{ static_cast<float>(p[2]), static_cast<float>(p[1]), static_cast<float>(p[0]) };
}

inline float distPtToSegSq(float px, float py, float ax, float ay, float bx, float by) {
    float vx = bx - ax, vy = by - ay;
    float wx = px - ax, wy = py - ay;
    float len2 = vx * vx + vy * vy;
    if (len2 <= 1e-6f) return wx * wx + wy * wy;
    float t = std::clamp((wx * vx + wy * vy) / len2, 0.0f, 1.0f);
    float dx = px - (ax + vx * t);
    float dy = py - (ay + vy * t);
    return dx * dx + dy * dy;
}

// 第 1 阶段：边界 BFS 逐层推进初值 + SOR 超松弛拉普拉斯调和扩散
void harmonicDiffuse(std::vector<FloatRGB>& img, const std::vector<uint8_t>& hole, int w, int h, int iterations) {
    const int n = w * h;
    std::vector<uint8_t> filled(static_cast<size_t>(n), 0);
    std::queue<int> q;

    auto hasKnownNbr = [&](int x, int y) -> bool {
        if (x > 0     && !hole[static_cast<size_t>(y) * w + (x - 1)]) return true;
        if (x + 1 < w && !hole[static_cast<size_t>(y) * w + (x + 1)]) return true;
        if (y > 0     && !hole[static_cast<size_t>(y - 1) * w + x])   return true;
        if (y + 1 < h && !hole[static_cast<size_t>(y + 1) * w + x])   return true;
        return false;
    };

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int idx = y * w + x;
            if (!hole[static_cast<size_t>(idx)]) {
                filled[static_cast<size_t>(idx)] = 1;
            } else if (hasKnownNbr(x, y)) {
                q.push(idx);
            }
        }
    }

    static constexpr int kDx[8] = { -1, 1, 0, 0, -1, 1, -1, 1 };
    static constexpr int kDy[8] = {  0, 0,-1, 1, -1,-1,  1, 1 };
    static constexpr float kWt[8] = { 1.0f, 1.0f, 1.0f, 1.0f, 0.7f, 0.7f, 0.7f, 0.7f };

    std::vector<uint8_t> queued(static_cast<size_t>(n), 0);
    while (!q.empty()) {
        int idx = q.front();
        q.pop();
        if (filled[static_cast<size_t>(idx)]) continue;
        int x = idx % w, y = idx / w;
        float sr = 0.0f, sg = 0.0f, sb = 0.0f, sw = 0.0f;
        for (int k = 0; k < 8; ++k) {
            int nx = x + kDx[k], ny = y + kDy[k];
            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
            int ni = ny * w + nx;
            if (filled[static_cast<size_t>(ni)]) {
                float wt = kWt[k];
                sr += img[static_cast<size_t>(ni)].r * wt;
                sg += img[static_cast<size_t>(ni)].g * wt;
                sb += img[static_cast<size_t>(ni)].b * wt;
                sw += wt;
            }
        }
        if (sw > 0.0f) {
            img[static_cast<size_t>(idx)] = FloatRGB{ sr / sw, sg / sw, sb / sw };
            filled[static_cast<size_t>(idx)] = 1;
            for (int k = 0; k < 4; ++k) {
                int nx = x + kDx[k], ny = y + kDy[k];
                if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
                int ni = ny * w + nx;
                if (!filled[static_cast<size_t>(ni)] && !queued[static_cast<size_t>(ni)]) {
                    queued[static_cast<size_t>(ni)] = 1;
                    q.push(ni);
                }
            }
        }
    }

    // 超松弛拉普拉斯迭代，得到无接缝平滑调和曲面
    std::vector<int> holeList;
    holeList.reserve(static_cast<size_t>(n) / 3);
    for (int y = 1; y < h - 1; ++y) {
        for (int x = 1; x < w - 1; ++x) {
            if (hole[static_cast<size_t>(y) * w + x]) holeList.push_back(y * w + x);
        }
    }
    constexpr float kOmega = 1.62f;
    for (int it = 0; it < iterations; ++it) {
        for (int idx : holeList) {
            const FloatRGB& l = img[static_cast<size_t>(idx - 1)];
            const FloatRGB& r = img[static_cast<size_t>(idx + 1)];
            const FloatRGB& u = img[static_cast<size_t>(idx - w)];
            const FloatRGB& d = img[static_cast<size_t>(idx + w)];
            FloatRGB& c = img[static_cast<size_t>(idx)];
            float avgR = 0.25f * (l.r + r.r + u.r + d.r);
            float avgG = 0.25f * (l.g + r.g + u.g + d.g);
            float avgB = 0.25f * (l.b + r.b + u.b + d.b);
            c.r = std::clamp(c.r + kOmega * (avgR - c.r), 0.0f, 255.0f);
            c.g = std::clamp(c.g + kOmega * (avgG - c.g), 0.0f, 255.0f);
            c.b = std::clamp(c.b + kOmega * (avgB - c.b), 0.0f, 255.0f);
        }
    }
}

// 评估洞外环带背景复杂度：纯色/平滑渐变返回 false（调和扩散已完美），有线条/纹理/照片背景返回 true 启用 PatchMatch
bool ringHasTextureOrStructure(const std::vector<FloatRGB>& img, const std::vector<uint8_t>& hole, int w, int h) {
    // 找距离洞 2..10px 的外环带（用 2 遍简易膨胀标记）
    std::vector<uint8_t> dist(static_cast<size_t>(w) * h, 255);
    std::queue<int> q;
    for (int i = 0; i < w * h; ++i) {
        if (hole[static_cast<size_t>(i)]) {
            dist[static_cast<size_t>(i)] = 0;
            q.push(i);
        }
    }
    static constexpr int kDx[4] = { -1, 1, 0, 0 };
    static constexpr int kDy[4] = {  0, 0,-1, 1 };
    while (!q.empty()) {
        int idx = q.front();
        q.pop();
        uint8_t d = dist[static_cast<size_t>(idx)];
        if (d >= 10) continue;
        int x = idx % w, y = idx / w;
        for (int k = 0; k < 4; ++k) {
            int nx = x + kDx[k], ny = y + kDy[k];
            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
            int ni = ny * w + nx;
            if (dist[static_cast<size_t>(ni)] > d + 1) {
                dist[static_cast<size_t>(ni)] = static_cast<uint8_t>(d + 1);
                q.push(ni);
            }
        }
    }

    double gradSum = 0.0;
    int strongEdgeCnt = 0;
    int ringCnt = 0;
    for (int y = 1; y < h - 1; ++y) {
        for (int x = 1; x < w - 1; ++x) {
            int idx = y * w + x;
            uint8_t d = dist[static_cast<size_t>(idx)];
            if (d < 2 || d > 10 || hole[static_cast<size_t>(idx)]) continue;
            const FloatRGB& l = img[static_cast<size_t>(idx - 1)];
            const FloatRGB& r = img[static_cast<size_t>(idx + 1)];
            const FloatRGB& u = img[static_cast<size_t>(idx - w)];
            const FloatRGB& b = img[static_cast<size_t>(idx + w)];
            float gx = std::fabs(r.r - l.r) + std::fabs(r.g - l.g) + std::fabs(r.b - l.b);
            float gy = std::fabs(b.r - u.r) + std::fabs(b.g - u.g) + std::fabs(b.b - u.b);
            float g = 0.5f * (gx + gy);
            gradSum += g;
            if (g >= 42.0f) ++strongEdgeCnt;
            ++ringCnt;
        }
    }
    if (ringCnt < 20) return false;
    double meanGrad = gradSum / static_cast<double>(ringCnt);
    double edgeFrac = static_cast<double>(strongEdgeCnt) / static_cast<double>(ringCnt);
    return (meanGrad >= 11.0 || edgeFrac >= 0.055);
}

// 判定洞边界外紧邻 1~2px 环带是否为近纯色背景：
// 用中位数 + MAD（对白色文字笔画、抗锯齿、图标边缘等离群点鲁棒），
// 纯色/平滑渐变返回 true —— 此时调和扩散已一次到位，不应再跑 PatchMatch。
bool ringIsFlatColor(const std::vector<FloatRGB>& img, const std::vector<uint8_t>& hole, int w, int h) {
    if (w < 6 || h < 6) return false;
    std::vector<FloatRGB> ring;
    ring.reserve(static_cast<size_t>(w) * 4);
    for (int y = 2; y < h - 2; ++y) {
        for (int x = 2; x < w - 2; ++x) {
            if (hole[static_cast<size_t>(y) * w + x]) continue;
            bool isNear = false;
            for (int dy = -2; dy <= 2 && !isNear; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    if (dx * dx + dy * dy > 4) continue;
                    if (hole[static_cast<size_t>(y + dy) * w + (x + dx)]) { isNear = true; break; }
                }
            }
            if (isNear) ring.push_back(img[static_cast<size_t>(y) * w + x]);
        }
    }
    if (ring.size() < 16) return false;

    auto medianOf = [](std::vector<float> v) {
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    std::vector<float> rs, gs, bs;
    rs.reserve(ring.size()); gs.reserve(ring.size()); bs.reserve(ring.size());
    for (const auto& c : ring) { rs.push_back(c.r); gs.push_back(c.g); bs.push_back(c.b); }
    const FloatRGB med{ medianOf(rs), medianOf(gs), medianOf(bs) };
    std::vector<float> dev;
    dev.reserve(ring.size());
    for (const auto& c : ring) {
        dev.push_back(std::max({ std::fabs(c.r - med.r), std::fabs(c.g - med.g), std::fabs(c.b - med.b) }));
    }
    return medianOf(dev) <= 12.0f;
}

// 第 2 阶段：单尺度 PatchMatch + EM 块投票重建（7x7 块，仅从完全非洞合法源采样）
void runPatchMatchLevel(std::vector<FloatRGB>& img, const std::vector<uint8_t>& hole,
                        int w, int h, int emRounds, int pmIters, uint32_t& rng) {
    constexpr int kR = 3; // 7x7 patch
    if (w <= kR * 2 + 2 || h <= kR * 2 + 2) return;

    // 预计算每个像素作为 7x7 源块中心是否完全合法（不含任何洞像素）
    std::vector<uint8_t> validSrc(static_cast<size_t>(w) * h, 0);
    std::vector<int> validSrcList;
    validSrcList.reserve(static_cast<size_t>(w) * h);
    for (int y = kR; y < h - kR; ++y) {
        for (int x = kR; x < w - kR; ++x) {
            bool ok = true;
            for (int dy = -kR; dy <= kR && ok; ++dy) {
                const uint8_t* hrow = hole.data() + static_cast<size_t>(y + dy) * w + (x - kR);
                for (int dx = 0; dx <= 2 * kR; ++dx) {
                    if (hrow[dx]) { ok = false; break; }
                }
            }
            if (ok) {
                int idx = y * w + x;
                validSrc[static_cast<size_t>(idx)] = 1;
                validSrcList.push_back(idx);
            }
        }
    }
    if (validSrcList.size() < 16) return;

    // 仅对包含洞像素的 7x7 目标块（洞内 + 外扩 kR 边界带）做匹配
    std::vector<uint8_t> needMatch(static_cast<size_t>(w) * h, 0);
    std::vector<int> targetList;
    targetList.reserve(static_cast<size_t>(w) * h / 2);
    for (int y = kR; y < h - kR; ++y) {
        for (int x = kR; x < w - kR; ++x) {
            bool touchesHole = false;
            for (int dy = -kR; dy <= kR && !touchesHole; ++dy) {
                const uint8_t* hrow = hole.data() + static_cast<size_t>(y + dy) * w + (x - kR);
                for (int dx = 0; dx <= 2 * kR; ++dx) {
                    if (hrow[dx]) { touchesHole = true; break; }
                }
            }
            if (touchesHole) {
                int idx = y * w + x;
                needMatch[static_cast<size_t>(idx)] = 1;
                targetList.push_back(idx);
            }
        }
    }
    if (targetList.empty()) return;

    std::vector<int> nnfX(static_cast<size_t>(w) * h, 0);
    std::vector<int> nnfY(static_cast<size_t>(w) * h, 0);
    std::vector<float> nnfCost(static_cast<size_t>(w) * h, 1e30f);

    // 边界已知像素给更高权重，强力锚定线条与色彩连续性
    auto patchCost = [&](int tx, int ty, int sx, int sy, float cutoff) -> float {
        float cost = 0.0f;
        for (int dy = -kR; dy <= kR; ++dy) {
            const FloatRGB* tRow = img.data() + static_cast<size_t>(ty + dy) * w + tx;
            const FloatRGB* sRow = img.data() + static_cast<size_t>(sy + dy) * w + sx;
            const uint8_t* hRow = hole.data() + static_cast<size_t>(ty + dy) * w + tx;
            for (int dx = -kR; dx <= kR; ++dx) {
                const FloatRGB& a = tRow[dx];
                const FloatRGB& b = sRow[dx];
                float dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
                float wt = hRow[dx] ? 1.0f : 2.6f;
                cost += (dr * dr + dg * dg + db * db) * wt;
            }
            if (cost >= cutoff) return cost;
        }
        return cost;
    };

    // 初始化 NNF：从合法源中随机抽样 3 次取最优初值
    const int nValid = static_cast<int>(validSrcList.size());
    for (int tidx : targetList) {
        int tx = tidx % w, ty = tidx / w;
        float bestC = 1e30f;
        int bestX = validSrcList[0] % w, bestY = validSrcList[0] / w;
        for (int s = 0; s < 3; ++s) {
            int si = validSrcList[static_cast<size_t>(xorshift32(rng) % static_cast<uint32_t>(nValid))];
            int sx = si % w, sy = si / w;
            float c = patchCost(tx, ty, sx, sy, bestC);
            if (c < bestC) { bestC = c; bestX = sx; bestY = sy; }
        }
        nnfX[static_cast<size_t>(tidx)] = bestX;
        nnfY[static_cast<size_t>(tidx)] = bestY;
        nnfCost[static_cast<size_t>(tidx)] = bestC;
    }

    const int maxRad = std::max(w, h);
    std::vector<FloatRGB> accum(static_cast<size_t>(w) * h);
    std::vector<float> accumW(static_cast<size_t>(w) * h);

    for (int em = 0; em < emRounds; ++em) {
        // 每轮 EM 重新评估现有 NNF 代价（因为上轮投票更新了洞内像素）
        if (em > 0) {
            for (int tidx : targetList) {
                int tx = tidx % w, ty = tidx / w;
                nnfCost[static_cast<size_t>(tidx)] =
                    patchCost(tx, ty, nnfX[static_cast<size_t>(tidx)], nnfY[static_cast<size_t>(tidx)], 1e30f);
            }
        }

        for (int it = 0; it < pmIters; ++it) {
            const bool rev = ((it & 1) != 0);
            const int step = rev ? -1 : 1;
            const int yBeg = rev ? (h - kR - 1) : kR;
            const int yEnd = rev ? (kR - 1) : (h - kR);
            const int xBeg = rev ? (w - kR - 1) : kR;
            const int xEnd = rev ? (kR - 1) : (w - kR);

            for (int y = yBeg; y != yEnd; y += step) {
                for (int x = xBeg; x != xEnd; x += step) {
                    int idx = y * w + x;
                    if (!needMatch[static_cast<size_t>(idx)]) continue;

                    float bestC = nnfCost[static_cast<size_t>(idx)];
                    int bestX = nnfX[static_cast<size_t>(idx)];
                    int bestY = nnfY[static_cast<size_t>(idx)];

                    auto tryCand = [&](int sx, int sy) {
                        if (sx < kR || sx >= w - kR || sy < kR || sy >= h - kR) return;
                        if (!validSrc[static_cast<size_t>(sy) * w + sx]) return;
                        float c = patchCost(x, y, sx, sy, bestC);
                        if (c < bestC) { bestC = c; bestX = sx; bestY = sy; }
                    };

                    // 1. 邻域传播（水平 + 垂直邻居位移）
                    int nx = x - step;
                    if (nx >= kR && nx < w - kR && needMatch[static_cast<size_t>(y) * w + nx]) {
                        int nidx = y * w + nx;
                        tryCand(nnfX[static_cast<size_t>(nidx)] + step, nnfY[static_cast<size_t>(nidx)]);
                    }
                    int ny = y - step;
                    if (ny >= kR && ny < h - kR && needMatch[static_cast<size_t>(ny) * w + x]) {
                        int nidx = ny * w + x;
                        tryCand(nnfX[static_cast<size_t>(nidx)], nnfY[static_cast<size_t>(nidx)] + step);
                    }

                    // 2. 指数衰减窗口随机搜索
                    for (int rad = maxRad; rad >= 2; rad /= 2) {
                        int rx = bestX + static_cast<int>(xorshift32(rng) % static_cast<uint32_t>(rad * 2 + 1)) - rad;
                        int ry = bestY + static_cast<int>(xorshift32(rng) % static_cast<uint32_t>(rad * 2 + 1)) - rad;
                        tryCand(rx, ry);
                    }

                    nnfX[static_cast<size_t>(idx)] = bestX;
                    nnfY[static_cast<size_t>(idx)] = bestY;
                    nnfCost[static_cast<size_t>(idx)] = bestC;
                }
            }
        }

        // 加权块投票更新所有洞内像素
        std::fill(accum.begin(), accum.end(), FloatRGB{});
        std::fill(accumW.begin(), accumW.end(), 0.0f);

        for (int tidx : targetList) {
            int tx = tidx % w, ty = tidx / w;
            int sx = nnfX[static_cast<size_t>(tidx)];
            int sy = nnfY[static_cast<size_t>(tidx)];
            float c = nnfCost[static_cast<size_t>(tidx)];
            float wt = 1.0f / (1.0f + c * 0.00018f);
            for (int dy = -kR; dy <= kR; ++dy) {
                int py = ty + dy;
                const uint8_t* hRow = hole.data() + static_cast<size_t>(py) * w + tx;
                const FloatRGB* sRow = img.data() + static_cast<size_t>(sy + dy) * w + sx;
                FloatRGB* aRow = accum.data() + static_cast<size_t>(py) * w + tx;
                float* wRow = accumW.data() + static_cast<size_t>(py) * w + tx;
                for (int dx = -kR; dx <= kR; ++dx) {
                    if (!hRow[dx]) continue;
                    aRow[dx].r += sRow[dx].r * wt;
                    aRow[dx].g += sRow[dx].g * wt;
                    aRow[dx].b += sRow[dx].b * wt;
                    wRow[dx] += wt;
                }
            }
        }
        for (int i = 0; i < w * h; ++i) {
            if (hole[static_cast<size_t>(i)] && accumW[static_cast<size_t>(i)] > 1e-6f) {
                float invW = 1.0f / accumW[static_cast<size_t>(i)];
                img[static_cast<size_t>(i)] = FloatRGB{
                    std::clamp(accum[static_cast<size_t>(i)].r * invW, 0.0f, 255.0f),
                    std::clamp(accum[static_cast<size_t>(i)].g * invW, 0.0f, 255.0f),
                    std::clamp(accum[static_cast<size_t>(i)].b * invW, 0.0f, 255.0f)
                };
            }
        }
    }
}

void downsampleHalf(const std::vector<FloatRGB>& src, const std::vector<uint8_t>& srcHole, int sw, int sh,
                    std::vector<FloatRGB>& dst, std::vector<uint8_t>& dstHole, int& dw, int& dh) {
    dw = std::max(1, (sw + 1) / 2);
    dh = std::max(1, (sh + 1) / 2);
    dst.assign(static_cast<size_t>(dw) * dh, FloatRGB{});
    dstHole.assign(static_cast<size_t>(dw) * dh, 0);
    for (int y = 0; y < dh; ++y) {
        int y0 = std::min(sh - 1, y * 2);
        int y1 = std::min(sh - 1, y * 2 + 1);
        for (int x = 0; x < dw; ++x) {
            int x0 = std::min(sw - 1, x * 2);
            int x1 = std::min(sw - 1, x * 2 + 1);
            int ids[4] = { y0 * sw + x0, y0 * sw + x1, y1 * sw + x0, y1 * sw + x1 };
            int knownCnt = 0;
            float sr = 0.0f, sg = 0.0f, sb = 0.0f;
            float ar = 0.0f, ag = 0.0f, ab = 0.0f;
            for (int id : ids) {
                ar += src[static_cast<size_t>(id)].r;
                ag += src[static_cast<size_t>(id)].g;
                ab += src[static_cast<size_t>(id)].b;
                if (!srcHole[static_cast<size_t>(id)]) {
                    sr += src[static_cast<size_t>(id)].r;
                    sg += src[static_cast<size_t>(id)].g;
                    sb += src[static_cast<size_t>(id)].b;
                    ++knownCnt;
                }
            }
            int di = y * dw + x;
            if (knownCnt >= 2) {
                dstHole[static_cast<size_t>(di)] = 0;
                dst[static_cast<size_t>(di)] = FloatRGB{ sr / knownCnt, sg / knownCnt, sb / knownCnt };
            } else {
                dstHole[static_cast<size_t>(di)] = 1;
                dst[static_cast<size_t>(di)] = FloatRGB{ ar * 0.25f, ag * 0.25f, ab * 0.25f };
            }
        }
    }
}

void upsampleIntoHole(const std::vector<FloatRGB>& coarse, int cw, int ch,
                      std::vector<FloatRGB>& fine, const std::vector<uint8_t>& fineHole, int fw, int fh) {
    for (int y = 0; y < fh; ++y) {
        float fy = (static_cast<float>(y) + 0.5f) * static_cast<float>(ch) / static_cast<float>(fh) - 0.5f;
        int y0 = std::clamp(static_cast<int>(std::floor(fy)), 0, ch - 1);
        int y1 = std::min(ch - 1, y0 + 1);
        float wy = std::clamp(fy - static_cast<float>(y0), 0.0f, 1.0f);
        for (int x = 0; x < fw; ++x) {
            int fi = y * fw + x;
            if (!fineHole[static_cast<size_t>(fi)]) continue;
            float fx = (static_cast<float>(x) + 0.5f) * static_cast<float>(cw) / static_cast<float>(fw) - 0.5f;
            int x0 = std::clamp(static_cast<int>(std::floor(fx)), 0, cw - 1);
            int x1 = std::min(cw - 1, x0 + 1);
            float wx = std::clamp(fx - static_cast<float>(x0), 0.0f, 1.0f);

            const FloatRGB& p00 = coarse[static_cast<size_t>(y0) * cw + x0];
            const FloatRGB& p10 = coarse[static_cast<size_t>(y0) * cw + x1];
            const FloatRGB& p01 = coarse[static_cast<size_t>(y1) * cw + x0];
            const FloatRGB& p11 = coarse[static_cast<size_t>(y1) * cw + x1];
            float w00 = (1.0f - wx) * (1.0f - wy);
            float w10 = wx * (1.0f - wy);
            float w01 = (1.0f - wx) * wy;
            float w11 = wx * wy;
            fine[static_cast<size_t>(fi)] = FloatRGB{
                p00.r * w00 + p10.r * w10 + p01.r * w01 + p11.r * w11,
                p00.g * w00 + p10.g * w10 + p01.g * w01 + p11.g * w11,
                p00.b * w00 + p10.b * w10 + p01.b * w01 + p11.b * w11
            };
        }
    }
}

bool solveSmartEraseCore(const ImageBuffer& fullImg, const RECT& maskBox,
                         const std::vector<uint8_t>& fullMaskInBox,
                         ImageBuffer& outPatch, RECT& outRect) {
    outPatch.reset();
    outRect = {};
    if (fullImg.empty()) return false;

    const int mbW = rectW(maskBox);
    const int mbH = rectH(maskBox);
    if (mbW < 2 || mbH < 2 || static_cast<int>(fullMaskInBox.size()) != mbW * mbH) return false;

    // 围绕抹除区扩充上下文源区域（供边界扩散与 PatchMatch 纹理检索）
    const int margin = std::clamp(std::max(mbW, mbH) * 2 / 3, 36, 92);
    const int roiX0 = std::clamp<int>(maskBox.left - margin, 0, fullImg.width - 1);
    const int roiY0 = std::clamp<int>(maskBox.top  - margin, 0, fullImg.height - 1);
    const int roiX1 = std::clamp<int>(maskBox.right  + margin, roiX0 + 1, fullImg.width);
    const int roiY1 = std::clamp<int>(maskBox.bottom + margin, roiY0 + 1, fullImg.height);
    const int roiW = roiX1 - roiX0;
    const int roiH = roiY1 - roiY0;
    if (roiW < 4 || roiH < 4) return false;

    std::vector<FloatRGB> roiImg(static_cast<size_t>(roiW) * roiH);
    std::vector<uint8_t> roiHole(static_cast<size_t>(roiW) * roiH, 0);
    int holeCount = 0;

    for (int y = 0; y < roiH; ++y) {
        const uint8_t* srcRow = fullImg.pixels.data() + static_cast<size_t>(roiY0 + y) * fullImg.stride() + static_cast<size_t>(roiX0) * 4;
        for (int x = 0; x < roiW; ++x) {
            roiImg[static_cast<size_t>(y) * roiW + x] = unpackBGRA(srcRow + static_cast<size_t>(x) * 4);
        }
    }
    for (int y = 0; y < mbH; ++y) {
        int dy = (maskBox.top + y) - roiY0;
        for (int x = 0; x < mbW; ++x) {
            if (fullMaskInBox[static_cast<size_t>(y) * mbW + x]) {
                int dx = (maskBox.left + x) - roiX0;
                roiHole[static_cast<size_t>(dy) * roiW + dx] = 1;
                ++holeCount;
            }
        }
    }
    if (holeCount == 0 || holeCount >= roiW * roiH - 16) return false;

    // 若工作区超大，先缩放至 maxSide <= 320 保证 < 45ms 实时手感
    constexpr int kMaxWorkSide = 320;
    const int maxDim = std::max(roiW, roiH);
    std::vector<FloatRGB> workImg;
    std::vector<uint8_t> workHole;
    int ww = roiW, wh = roiH;
    const bool scaledDown = (maxDim > kMaxWorkSide);
    if (scaledDown) {
        float s = static_cast<float>(kMaxWorkSide) / static_cast<float>(maxDim);
        ww = std::max(16, static_cast<int>(std::lround(roiW * s)));
        wh = std::max(16, static_cast<int>(std::lround(roiH * s)));
        workImg.resize(static_cast<size_t>(ww) * wh);
        workHole.assign(static_cast<size_t>(ww) * wh, 0);
        for (int y = 0; y < wh; ++y) {
            int sy = std::clamp(static_cast<int>((y + 0.5f) * roiH / wh), 0, roiH - 1);
            for (int x = 0; x < ww; ++x) {
                int sx = std::clamp(static_cast<int>((x + 0.5f) * roiW / ww), 0, roiW - 1);
                workImg[static_cast<size_t>(y) * ww + x] = roiImg[static_cast<size_t>(sy) * roiW + sx];
                workHole[static_cast<size_t>(y) * ww + x] = roiHole[static_cast<size_t>(sy) * roiW + sx];
            }
        }
    } else {
        workImg = roiImg;
        workHole = roiHole;
    }

    // 第 1 阶段：调和扩散（纯色/渐变背景一次到位）
    harmonicDiffuse(workImg, workHole, ww, wh, 32);

    // 第 2 阶段：纯色/近纯色背景调和扩散已一次到位，跳过 PatchMatch（否则会把洞外白/浅色块灌进洞）；
    // 仅当背景非纯色且周边存在线条/纹理/照片结构时，才启用多尺度 PatchMatch 纹理重建
    if (!ringIsFlatColor(workImg, workHole, ww, wh) &&
        ringHasTextureOrStructure(workImg, workHole, ww, wh)) {
        uint32_t rng = 0x9E3779B9u ^ static_cast<uint32_t>(ww * 73856093u ^ wh * 19349663u ^ holeCount);
        if (std::min(ww, wh) >= 64) {
            std::vector<FloatRGB> lvl1;
            std::vector<uint8_t> hole1;
            int w1 = 0, h1 = 0;
            downsampleHalf(workImg, workHole, ww, wh, lvl1, hole1, w1, h1);
            if (std::min(w1, h1) >= 32) {
                std::vector<FloatRGB> lvl2;
                std::vector<uint8_t> hole2;
                int w2 = 0, h2 = 0;
                downsampleHalf(lvl1, hole1, w1, h1, lvl2, hole2, w2, h2);
                harmonicDiffuse(lvl2, hole2, w2, h2, 20);
                runPatchMatchLevel(lvl2, hole2, w2, h2, 3, 4, rng);
                upsampleIntoHole(lvl2, w2, h2, lvl1, hole1, w1, h1);
            }
            runPatchMatchLevel(lvl1, hole1, w1, h1, 2, 4, rng);
            upsampleIntoHole(lvl1, w1, h1, workImg, workHole, ww, wh);
        }
        runPatchMatchLevel(workImg, workHole, ww, wh, 2, 3, rng);
    }

    if (scaledDown) {
        upsampleIntoHole(workImg, ww, wh, roiImg, roiHole, roiW, roiH);
    } else {
        roiImg = std::move(workImg);
    }

    // 构建最终局部输出补丁（外扩 2px 做平滑羽化 Alpha，预乘 BGRA 直接交 D2D 渲染零硬边）
    const int pad = 2;
    const int outX0 = std::max<int>(roiX0, maskBox.left - pad);
    const int outY0 = std::max<int>(roiY0, maskBox.top - pad);
    const int outX1 = std::min<int>(roiX1, maskBox.right + pad);
    const int outY1 = std::min<int>(roiY1, maskBox.bottom + pad);
    const int outW = outX1 - outX0;
    const int outH = outY1 - outY0;
    if (outW <= 0 || outH <= 0) return false;

    outPatch.width = outW;
    outPatch.height = outH;
    outPatch.pixels.assign(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4, 0);
    outRect = RECT{ outX0, outY0, outX1, outY1 };

    // 计算 2px 羽化柔和 Alpha（洞内 255，紧邻洞 1px 为 170，2px 为 75，其余 0）
    for (int y = 0; y < outH; ++y) {
        int ry = (outY0 + y) - roiY0;
        uint8_t* dstRow = outPatch.pixels.data() + static_cast<size_t>(y) * outPatch.stride();
        for (int x = 0; x < outW; ++x) {
            int rx = (outX0 + x) - roiX0;
            uint8_t a = 0;
            if (roiHole[static_cast<size_t>(ry) * roiW + rx]) {
                a = 255;
            } else {
                int minD2 = 99;
                for (int dy = -2; dy <= 2; ++dy) {
                    int ny = ry + dy;
                    if (ny < 0 || ny >= roiH) continue;
                    for (int dx = -2; dx <= 2; ++dx) {
                        int nx = rx + dx;
                        if (nx < 0 || nx >= roiW) continue;
                        if (roiHole[static_cast<size_t>(ny) * roiW + nx]) {
                            int d2 = dx * dx + dy * dy;
                            if (d2 < minD2) minD2 = d2;
                        }
                    }
                }
                if (minD2 <= 1) a = 150;
                else if (minD2 <= 2) a = 80;
                else if (minD2 <= 4) a = 32;
            }
            const FloatRGB& c = roiImg[static_cast<size_t>(ry) * roiW + rx];
            const int bVal = std::clamp(static_cast<int>(std::lround(c.b)), 0, 255);
            const int gVal = std::clamp(static_cast<int>(std::lround(c.g)), 0, 255);
            const int rVal = std::clamp(static_cast<int>(std::lround(c.r)), 0, 255);
            // 预乘 Alpha（D2D1_ALPHA_MODE_PREMULTIPLIED）
            dstRow[x * 4 + 0] = static_cast<uint8_t>((bVal * a + 127) / 255);
            dstRow[x * 4 + 1] = static_cast<uint8_t>((gVal * a + 127) / 255);
            dstRow[x * 4 + 2] = static_cast<uint8_t>((rVal * a + 127) / 255);
            dstRow[x * 4 + 3] = a;
        }
    }
    return true;
}

} // namespace

bool computeSmartEraseRect(const ImageBuffer& fullImg, const D2D1_RECT_F& normRect,
                           ImageBuffer& outPatch, RECT& outRect) {
    if (fullImg.empty()) return false;
    int x0 = std::clamp(static_cast<int>(std::floor(normRect.left)),   0, fullImg.width - 1);
    int y0 = std::clamp(static_cast<int>(std::floor(normRect.top)),    0, fullImg.height - 1);
    int x1 = std::clamp(static_cast<int>(std::ceil(normRect.right)),   x0 + 1, fullImg.width);
    int y1 = std::clamp(static_cast<int>(std::ceil(normRect.bottom)),  y0 + 1, fullImg.height);
    int w = x1 - x0, h = y1 - y0;
    if (w < 3 || h < 3) return false;
    std::vector<uint8_t> mask(static_cast<size_t>(w) * h, 1);
    return solveSmartEraseCore(fullImg, RECT{ x0, y0, x1, y1 }, mask, outPatch, outRect);
}

bool computeSmartEraseStroke(const ImageBuffer& fullImg, const std::vector<D2D1_POINT_2F>& points,
                             float brushDiameter, ImageBuffer& outPatch, RECT& outRect) {
    if (fullImg.empty() || points.empty()) return false;
    const float rad = std::max(4.0f, brushDiameter * 0.5f);
    float minX = points[0].x, maxX = points[0].x, minY = points[0].y, maxY = points[0].y;
    for (const auto& p : points) {
        minX = std::min(minX, p.x); maxX = std::max(maxX, p.x);
        minY = std::min(minY, p.y); maxY = std::max(maxY, p.y);
    }
    int x0 = std::clamp(static_cast<int>(std::floor(minX - rad)), 0, fullImg.width - 1);
    int y0 = std::clamp(static_cast<int>(std::floor(minY - rad)), 0, fullImg.height - 1);
    int x1 = std::clamp(static_cast<int>(std::ceil(maxX + rad)),  x0 + 1, fullImg.width);
    int y1 = std::clamp(static_cast<int>(std::ceil(maxY + rad)),  y0 + 1, fullImg.height);
    int w = x1 - x0, h = y1 - y0;
    if (w < 3 || h < 3) return false;

    const float rad2 = rad * rad;
    std::vector<uint8_t> mask(static_cast<size_t>(w) * h, 0);
    if (points.size() == 1) {
        for (int y = 0; y < h; ++y) {
            float py = static_cast<float>(y0 + y) + 0.5f;
            float dy = py - points[0].y;
            for (int x = 0; x < w; ++x) {
                float px = static_cast<float>(x0 + x) + 0.5f;
                float dx = px - points[0].x;
                if (dx * dx + dy * dy <= rad2) mask[static_cast<size_t>(y) * w + x] = 1;
            }
        }
    } else {
        // 逐线段仅扫描该线段外扩 rad 的局部包围盒：与全框遍历逐像素数学等价，复杂度由 O(W*H*N) 降至近似线性
        for (size_t k = 1; k < points.size(); ++k) {
            const float ax = points[k - 1].x, ay = points[k - 1].y;
            const float bx = points[k].x,     by = points[k].y;
            const int sx0 = std::clamp(static_cast<int>(std::floor(std::min(ax, bx) - rad)) - x0, 0, w);
            const int sy0 = std::clamp(static_cast<int>(std::floor(std::min(ay, by) - rad)) - y0, 0, h);
            const int sx1 = std::clamp(static_cast<int>(std::ceil(std::max(ax, bx) + rad)) - x0, sx0, w);
            const int sy1 = std::clamp(static_cast<int>(std::ceil(std::max(ay, by) + rad)) - y0, sy0, h);
            for (int y = sy0; y < sy1; ++y) {
                float py = static_cast<float>(y0 + y) + 0.5f;
                uint8_t* mRow = mask.data() + static_cast<size_t>(y) * w;
                for (int x = sx0; x < sx1; ++x) {
                    if (mRow[x]) continue;
                    float px = static_cast<float>(x0 + x) + 0.5f;
                    if (distPtToSegSq(px, py, ax, ay, bx, by) <= rad2) {
                        mRow[x] = 1;
                    }
                }
            }
        }
    }
    return solveSmartEraseCore(fullImg, RECT{ x0, y0, x1, y1 }, mask, outPatch, outRect);
}

} // namespace yg
