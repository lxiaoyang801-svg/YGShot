#include "scroll_capture.h"
#include "capture.h"
#include "dxgi_capture.h"
#include "lang.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include <cstring>
#include <thread>

namespace yg {

namespace {

constexpr wchar_t kScrollClass[] = L"YGShot_ScrollAuxWindow";
constexpr UINT_PTR kTimerGrab = 1;
constexpr UINT_PTR kTimerAutoScroll = 2;
constexpr UINT kTickActiveMs = 16;   // 60FPS 高速采样，同手速下单帧滚动位移减半
constexpr UINT kTickQuietMs  = 45;   // 静默期仅温和降频到 45ms，彻底消灭 120ms 起步盲区
constexpr int  kQuietSlowAfter = 120; // 连续静止 ~2 秒后再降频
constexpr int  kTailRefreshTick = 6;  // 停稳 ~100ms 后刷新尾部清晰帧
constexpr UINT kAutoScrollMs = 220;
constexpr int kHkCancel = 9001;
constexpr int kHkDone   = 9002;
constexpr UINT WM_SCROLL_OCR_DONE = WM_APP + 210;

// 高效率纯整型双阶段匹配常量（失配率统一用 0..1024 定点数表示，零浮点/零堆分配）
constexpr int kBadScale        = 1024;
constexpr int kMatchTol        = 7;    // 帧间亮度容差（抗亚像素平滑滚动/抗锯齿微差）
constexpr int kAnchorTol       = 12;   // 画布落点亮度容差
constexpr int kFineBadCap      = 256;  // 0.25 帧间位移置信上限
constexpr int kFineBadGap      = 46;   // 0.045 最佳与次佳位移分离度
constexpr int kPlaceBadCap     = 358;  // 0.35 画布落点失配上限
constexpr int kPlaceGap        = 51;   // 0.05 画布落点分离度
constexpr int kTieEps          = 20;   // 0.02 平局容差
constexpr int kTieSpan         = 40;   // 远距平局判定间距
constexpr int kRelocalizeLimit = 12;   // 连续失配帧数阈值（失配期间保留基准帧，微回滚即可瞬时接回）

inline uint8_t bgraLuma(const uint8_t* p) {
    return static_cast<uint8_t>((29u * p[0] + 150u * p[1] + 77u * p[2]) >> 8);
}

// 计算左右忽略列范围（跳过窗口描边与右侧滚动条）
inline void activeColRange(int width, int cols, int colStepX, int& c0, int& c1) {
    int leftPx = std::clamp(width / 100, 2, 12);
    int rightPx = std::clamp(width / 40, 16, 40);
    c0 = std::clamp(leftPx / std::max(1, colStepX), 0, std::max(0, cols - 8));
    c1 = std::clamp(cols - (rightPx + std::max(1, colStepX) - 1) / std::max(1, colStepX),
                    c0 + std::min(8, cols), cols);
}

// 线性 O(n) 截尾均值（nth_element 替代 sort，剔除最差 dropPct% 异常行以屏蔽悬浮按钮与渐变遮罩）
int trimmedMeanFixed(std::vector<uint16_t>& vals, int dropPct) {
    const size_t n = vals.size();
    if (n == 0) return kBadScale;
    const size_t drop = (n * static_cast<size_t>(dropPct)) / 100;
    const size_t keep = (n > drop) ? std::max<size_t>(1, n - drop) : 1;
    if (keep < n) {
        std::nth_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(keep), vals.end());
    }
    uint32_t sum = 0;
    for (size_t i = 0; i < keep; ++i) sum += vals[i];
    return static_cast<int>(sum / static_cast<uint32_t>(keep));
}

} // namespace

// ==================== ScrollStitcher ====================

void ScrollStitcher::FrameProfile::build(const uint8_t* bgra, int width, int height) {
    w = width;
    h = height;
    // 横向抽样控制在 48~128 列（2 条 Cache Line 内，兼顾稀疏白底文字精度与 L1/L2 速度）
    cols = std::min(width, std::clamp(width / 5, 48, 128));
    colStepX = std::max(1, width / std::max(1, cols));

    const size_t total = static_cast<size_t>(cols) * static_cast<size_t>(h);
    lum.resize(total);
    feat.assign(total, 0);
    rowHasFeat.assign(static_cast<size_t>(h), 0);
    rowChanged.assign(static_cast<size_t>(h), 0);

    const size_t rowBytes = static_cast<size_t>(width) * 4;
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = bgra + static_cast<size_t>(y) * rowBytes;
        uint8_t* lOut = lum.data() + static_cast<size_t>(y) * cols;
        for (int c = 0; c < cols; ++c) {
            lOut[c] = bgraLuma(row + static_cast<size_t>(sampleX(c)) * 4);
        }
    }

    // 标记前景特征点（文字笔画 / 图标 / 边框 / 纹理），过滤白底或暗底空白行
    for (int y = 0; y < h; ++y) {
        const size_t base = static_cast<size_t>(y) * cols;
        const int bgLum = (static_cast<int>(lum[base]) + static_cast<int>(lum[base + cols - 1])) >> 1;
        int featCnt = 0;
        for (int c = 0; c < cols; ++c) {
            int v = lum[base + c];
            bool isFeat = (std::abs(v - bgLum) > 10)
                       || (c > 0 && std::abs(v - static_cast<int>(lum[base + c - 1])) > 8)
                       || (c + 1 < cols && std::abs(v - static_cast<int>(lum[base + c + 1])) > 8)
                       || (y > 0 && std::abs(v - static_cast<int>(lum[base - cols + c])) > 8)
                       || (y + 1 < h && std::abs(v - static_cast<int>(lum[base + cols + c])) > 8);
            if (isFeat) {
                feat[base + c] = 1;
                ++featCnt;
            }
        }
        rowHasFeat[static_cast<size_t>(y)] = (featCnt >= 3) ? 1 : 0;
    }
}

bool ScrollStitcher::FrameProfile::sameAs(const FrameProfile& o) const {
    return w == o.w && h == o.h && cols == o.cols && lum == o.lum;
}

void ScrollStitcher::FrameProfile::markChanged(const FrameProfile& prev) {
    rowChanged.assign(static_cast<size_t>(h), 0);
    if (prev.cols != cols || prev.h != h) return;
    for (int y = 0; y < h; ++y) {
        int changed = 0;
        const uint8_t* curRow = lum.data() + static_cast<size_t>(y) * cols;
        const uint8_t* prevRow = prev.lum.data() + static_cast<size_t>(y) * cols;
        for (int c = 0; c < cols; ++c) {
            if (std::abs(static_cast<int>(curRow[c]) - static_cast<int>(prevRow[c])) > 5) {
                ++changed;
            }
        }
        rowChanged[static_cast<size_t>(y)] = changed;
    }
}

int ScrollStitcher::identicalEdgeRun(const FrameProfile& prev, const FrameProfile& cur,
                                     bool fromBottom, int c0, int c1) {
    const int tolCount = std::max(1, (c1 - c0) / 50);
    const int maxRun = cur.h / 2;
    int run = 0;
    for (; run < maxRun; ++run) {
        int y = fromBottom ? (cur.h - 1 - run) : run;
        const uint8_t* curRow = cur.lum.data() + static_cast<size_t>(y) * cur.cols;
        const uint8_t* prevRow = prev.lum.data() + static_cast<size_t>(y) * cur.cols;
        int diffCnt = 0;
        for (int c = c0; c < c1; ++c) {
            if (std::abs(static_cast<int>(curRow[c]) - static_cast<int>(prevRow[c])) > 5) {
                if (++diffCnt > tolCount) return run;
            }
        }
    }
    return run;
}

bool ScrollStitcher::edgeIsBar(const FrameProfile& cur, int run, bool fromBottom, int c0, int c1) {
    if (run < 6 || run >= cur.h - 12) return false;
    const int activeCols = std::max(1, c1 - c0);
    const int yStart = fromBottom ? (cur.h - run) : 0;
    const int yEnd   = fromBottom ? cur.h : run;

    int gradSum = 0;
    int barLumSum = 0;
    int n = 0;
    for (int y = yStart; y < yEnd; ++y) {
        const uint8_t* row = cur.lum.data() + static_cast<size_t>(y) * cur.cols;
        for (int c = c0; c < c1; ++c) {
            int v = row[c];
            barLumSum += v;
            if (c + 1 < c1) gradSum += std::abs(v - static_cast<int>(row[c + 1]));
            if (y + 1 < yEnd) gradSum += std::abs(v - static_cast<int>(row[cur.cols + c]));
            ++n;
        }
    }
    if (n <= 0) return false;
    // 1) 带文字/图标/分割线的纹理顶底栏
    if (gradSum >= n * 8) return true;

    // 2) 纯色固定顶底栏：内侧紧贴区域正在滚动且存在明显亮度跳变
    const int innerStart = fromBottom ? std::max(0, yStart - 6) : yEnd;
    const int innerEnd   = fromBottom ? yStart : std::min(cur.h, yEnd + 6);
    if (innerEnd <= innerStart) return false;

    int innerChanged = 0;
    int innerLumSum = 0;
    int inN = 0;
    for (int y = innerStart; y < innerEnd; ++y) {
        innerChanged += cur.rowChanged[static_cast<size_t>(y)];
        const uint8_t* row = cur.lum.data() + static_cast<size_t>(y) * cur.cols;
        for (int c = c0; c < c1; ++c) {
            innerLumSum += row[c];
            ++inN;
        }
    }
    if (inN <= 0 || innerChanged < std::max(4, activeCols / 10)) return false;
    return std::abs((barLumSum / n) - (innerLumSum / inN)) >= 18;
}

bool ScrollStitcher::init(int width, int height) {
    reset();
    if (width < 32 || height < 32) return false;

    w_ = width;
    h_ = height;
    cols_ = std::min(width, std::clamp(width / 5, 48, 128));
    maskCols_ = (width + 7) / 8;
    rowBytes_ = static_cast<size_t>(w_) * 4;
    maxRows_ = std::max(2 * h_, std::min(kMaxRows, static_cast<int>(kMaxBytes / rowBytes_)));

    try {
        canvas_.reserve(std::min<size_t>(kMaxBytes, static_cast<size_t>(h_) * 6 * rowBytes_));
        canvasLum_.reserve(static_cast<size_t>(h_) * 6 * static_cast<size_t>(cols_));
        canvasFeat_.reserve(static_cast<size_t>(h_) * 6 * static_cast<size_t>(cols_));
        canvasStatic_.reserve(static_cast<size_t>(h_) * 6 * static_cast<size_t>(maskCols_));
        frameStatic_.assign(static_cast<size_t>(h_) * static_cast<size_t>(maskCols_), 0);
        staticRaw_.assign(static_cast<size_t>(h_) * static_cast<size_t>(maskCols_), 0);
        prevPixels_.resize(static_cast<size_t>(h_) * rowBytes_);
        badScratch_.reserve(static_cast<size_t>(h_));
    } catch (...) {
        reset();
        return false;
    }
    return true;
}

void ScrollStitcher::reset() {
    w_ = h_ = cols_ = maskCols_ = maxRows_ = 0;
    rowBytes_ = 0;
    first_ = true;
    lost_ = false;
    full_ = false;
    tailRefreshed_ = false;
    bottomBarTrimmed_ = false;
    canvas_.clear();       canvas_.shrink_to_fit();
    canvasLum_.clear();    canvasLum_.shrink_to_fit();
    canvasFeat_.clear();   canvasFeat_.shrink_to_fit();
    canvasStatic_.clear(); canvasStatic_.shrink_to_fit();
    frameStatic_.clear();  frameStatic_.shrink_to_fit();
    staticRaw_.clear();    staticRaw_.shrink_to_fit();
    canvasH_ = 0;
    pos_ = 0;
    predicted_ = 0;
    dirtyFromRow_ = 0;
    prev_ = {};
    prevPixels_.clear(); prevPixels_.shrink_to_fit();
    badScratch_.clear();
    fixedTop_ = fixedBottom_ = 0;
    candTop_ = candBottom_ = 0;
    topHits_ = bottomHits_ = topMiss_ = bottomMiss_ = 0;
    lastShift_ = 0;
    haveShift_ = false;
    lostMotion_ = 0;
}

void ScrollStitcher::syncCanvasCache(int dstStart, int srcStart, int rows, const FrameProfile& cur) {
    if (rows <= 0 || cols_ <= 0 || cur.cols != cols_) return;
    const size_t cStride = static_cast<size_t>(cols_);
    std::memcpy(canvasLum_.data() + static_cast<size_t>(dstStart) * cStride,
                cur.lum.data() + static_cast<size_t>(srcStart) * cStride,
                static_cast<size_t>(rows) * cStride);
    std::memcpy(canvasFeat_.data() + static_cast<size_t>(dstStart) * cStride,
                cur.feat.data() + static_cast<size_t>(srcStart) * cStride,
                static_cast<size_t>(rows) * cStride);
}

void ScrollStitcher::detectStaticOverlay(const uint8_t* frame, int shift, int prevPos) {
    if (!frame || prevPixels_.empty() || maskCols_ <= 0 || std::abs(shift) < 6) return;
    const int cTop = contentTop();
    const int cBot = contentBottom();
    const size_t mStride = static_cast<size_t>(maskCols_);
    std::fill(staticRaw_.begin(), staticRaw_.end(), static_cast<uint8_t>(0));
    std::vector<uint8_t> rowSame(mStride, 0);

    for (int y = cTop; y < cBot; ++y) {
        const uint8_t* curRow = frame + static_cast<size_t>(y) * rowBytes_;
        const uint8_t* prevRow = prevPixels_.data() + static_cast<size_t>(y) * rowBytes_;
        uint8_t* rawOut = staticRaw_.data() + static_cast<size_t>(y) * mStride;
        std::fill(rowSame.begin(), rowSame.end(), static_cast<uint8_t>(0));

        // 估计当前行两侧背景基准色（跳过滚动条，取左右内缩像素均值）
        const int bgL = std::min(w_ - 1, std::max(0, w_ / 16));
        const int bgR = std::max(0, std::min(w_ - 1, w_ - std::max(16, w_ / 16)));
        const uint8_t* pBgL = curRow + static_cast<size_t>(bgL) * 4;
        const uint8_t* pBgR = curRow + static_cast<size_t>(bgR) * 4;

        for (int bx = 0; bx < maskCols_; ++bx) {
            const int x0 = bx * 8;
            const int x1 = std::min(w_, x0 + 8);
            int sumSame = 0, maxSame = 0;
            int minR = 255, maxR = 0, minG = 255, maxG = 0, minB = 255, maxB = 0;
            int sumB = 0, sumG = 0, sumR = 0, cnt = 0;
            for (int x = x0; x < x1; ++x) {
                const uint8_t* cp = curRow + static_cast<size_t>(x) * 4;
                const uint8_t* pp = prevRow + static_cast<size_t>(x) * 4;
                int d = std::max({ std::abs(int(cp[0]) - int(pp[0])),
                                   std::abs(int(cp[1]) - int(pp[1])),
                                   std::abs(int(cp[2]) - int(pp[2])) });
                sumSame += d;
                if (d > maxSame) maxSame = d;
                sumB += cp[0]; sumG += cp[1]; sumR += cp[2];
                minB = std::min(minB, int(cp[0])); maxB = std::max(maxB, int(cp[0]));
                minG = std::min(minG, int(cp[1])); maxG = std::max(maxG, int(cp[1]));
                minR = std::min(minR, int(cp[2])); maxR = std::max(maxR, int(cp[2]));
                ++cnt;
            }
            if (cnt <= 0) continue;
            if (maxSame <= 10 && sumSame <= cnt * 4) {
                rowSame[bx] = 1;
                int range = std::max({ maxR - minR, maxG - minG, maxB - minB });
                int avgB = sumB / cnt, avgG = sumG / cnt, avgR = sumR / cnt;
                int diffL = std::max({ std::abs(avgB - int(pBgL[0])), std::abs(avgG - int(pBgL[1])), std::abs(avgR - int(pBgL[2])) });
                int diffR = std::max({ std::abs(avgB - int(pBgR[0])), std::abs(avgG - int(pBgR[1])), std::abs(avgR - int(pBgR[2])) });
                // 含明显纹理 或 明显异于页面底色的实心色块（如红 ↓ 按钮/蓝色输入法栏），绝不误伤纯白行间距
                if (range >= 16 || std::min(diffL, diffR) >= 24) {
                    rawOut[bx] = 1;
                }
            }
        }

        // 水平闭合：若同一行两个静态边框格间距 <= 32 格(256px) 且中间全部静止，一并标为悬浮窗内部（如白底蓝框气泡）
        int lastHit = -1;
        for (int bx = 0; bx < maskCols_; ++bx) {
            if (rawOut[bx]) {
                if (lastHit >= 0 && bx - lastHit > 1 && bx - lastHit <= 32) {
                    bool allStatic = true;
                    for (int k = lastHit + 1; k < bx; ++k) {
                        if (!rowSame[k]) { allStatic = false; break; }
                    }
                    if (allStatic) {
                        for (int k = lastHit + 1; k < bx; ++k) rawOut[k] = 1;
                    }
                }
                lastHit = bx;
            }
        }
    }

    // 去噪并向四周轻度膨胀（左右 1 格=8px、上下 3 行），覆盖输入法条/气泡圆角与阴影边
    std::fill(frameStatic_.begin(), frameStatic_.end(), static_cast<uint8_t>(0));
    for (int y = cTop; y < cBot; ++y) {
        const uint8_t* rCur = staticRaw_.data() + static_cast<size_t>(y) * mStride;
        for (int bx = 0; bx < maskCols_; ++bx) {
            if (!rCur[bx]) continue;
            bool hasNeighbor = (bx > 0 && rCur[bx - 1]) || (bx + 1 < maskCols_ && rCur[bx + 1]) ||
                               (y > cTop && staticRaw_[static_cast<size_t>(y - 1) * mStride + bx]) ||
                               (y + 1 < cBot && staticRaw_[static_cast<size_t>(y + 1) * mStride + bx]);
            if (!hasNeighbor) continue;
            int yLo = std::max(cTop, y - 3);
            int yHi = std::min(cBot - 1, y + 3);
            int xLo = std::max(0, bx - 1);
            int xHi = std::min(maskCols_ - 1, bx + 1);
            for (int yy = yLo; yy <= yHi; ++yy) {
                uint8_t* outRow = frameStatic_.data() + static_cast<size_t>(yy) * mStride;
                for (int xx = xLo; xx <= xHi; ++xx) outRow[xx] = 1;
            }
        }
    }

    // 回标上一帧落点对应的画布格，确保第 1 帧印进去的悬浮物在滑出悬浮区后自动洗净
    for (int y = cTop; y < cBot; ++y) {
        int cy = prevPos + y;
        if (cy < cTop || cy >= canvasH_) continue;
        const uint8_t* fRow = frameStatic_.data() + static_cast<size_t>(y) * mStride;
        uint8_t* cRow = canvasStatic_.data() + static_cast<size_t>(cy) * mStride;
        for (int bx = 0; bx < maskCols_; ++bx) {
            if (fRow[bx]) cRow[bx] = 1;
        }
    }
}

void ScrollStitcher::cleanStaticCellsInCanvas(const uint8_t* frame, const FrameProfile& cur) {
    if (!frame || maskCols_ <= 0 || cols_ <= 0 || cur.cols != cols_) return;
    const int cTop = contentTop();
    const int cBot = contentBottom();
    const size_t mStride = static_cast<size_t>(maskCols_);
    const size_t cStride = static_cast<size_t>(cols_);

    for (int y = cTop; y < cBot; ++y) {
        const int cy = pos_ + y;
        if (cy < cTop || cy >= canvasH_) continue;
        const uint8_t* fMask = frameStatic_.data() + static_cast<size_t>(y) * mStride;
        uint8_t* cMask = canvasStatic_.data() + static_cast<size_t>(cy) * mStride;
        bool rowCleaned = false;
        for (int bx = 0; bx < maskCols_; ++bx) {
            if (cMask[bx] && !fMask[bx]) {
                const int x0 = bx * 8;
                const int x1 = std::min(w_, x0 + 8);
                std::memcpy(canvas_.data() + static_cast<size_t>(cy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                            frame + static_cast<size_t>(y) * rowBytes_ + static_cast<size_t>(x0) * 4,
                            static_cast<size_t>(x1 - x0) * 4);
                cMask[bx] = 0;
                rowCleaned = true;
            }
        }
        if (rowCleaned) {
            // 同步更新受影响行的亮度/特征抽样缓存
            uint8_t* dstLum = canvasLum_.data() + static_cast<size_t>(cy) * cStride;
            uint8_t* dstFeat = canvasFeat_.data() + static_cast<size_t>(cy) * cStride;
            const uint8_t* srcLum = cur.lum.data() + static_cast<size_t>(y) * cStride;
            const uint8_t* srcFeat = cur.feat.data() + static_cast<size_t>(y) * cStride;
            for (int c = 0; c < cols_; ++c) {
                int bx = cur.sampleX(c) / 8;
                if (bx < maskCols_ && !cMask[bx]) {
                    dstLum[c] = srcLum[c];
                    dstFeat[c] = srcFeat[c];
                }
            }
            dirtyFromRow_ = std::min(dirtyFromRow_, cy);
        }
    }
}

ScrollStitcher::Step ScrollStitcher::matchStep(const FrameProfile& prev, const FrameProfile& cur,
                                               int hint, bool haveHint) const {
    Step st{};
    int c0 = 0, c1 = cur.cols;
    activeColRange(w_, cur.cols, cur.colStepX, c0, c1);

    st.staticTop = identicalEdgeRun(prev, cur, false, c0, c1);
    st.staticBottom = identicalEdgeRun(prev, cur, true, c0, c1);
    st.topIsBar = edgeIsBar(cur, st.staticTop, false, c0, c1);
    st.bottomIsBar = edgeIsBar(cur, st.staticBottom, true, c0, c1);

    int topB = std::max(fixedTop_, st.topIsBar ? st.staticTop : 0);
    int botB = h_ - std::max(fixedBottom_, st.bottomIsBar ? st.staticBottom : 0);
    if (botB - topB < std::max(24, h_ / 4)) {
        topB = fixedTop_;
        botB = h_ - fixedBottom_;
    }
    if (botB - topB < 16) {
        topB = 0;
        botB = h_;
    }

    const int activeH = botB - topB;
    const int maxShift = std::max(16, (activeH * 90) / 100);
    const int minOverlap = std::max(12, activeH / 10);

    // 预收集 prev 中有前景特征的行，避免等步长采样周期性落进白底文字行间距
    std::vector<int> featRows;
    featRows.reserve(static_cast<size_t>(activeH));
    for (int y = topB; y < botB; ++y) {
        if (prev.rowHasFeat[static_cast<size_t>(y)]) featRows.push_back(y);
    }
    if (featRows.size() < 12) {
        featRows.clear();
        for (int y = topB; y < botB; y += 2) featRows.push_back(y);
    }

    auto evalShift = [&](int shift, int targetRows, int colStep, int dropPct, bool coarseFuzzy) -> int {
        const int yStart = std::max(topB, topB - shift);
        const int yEnd   = std::min(botB, botB - shift);
        if (yEnd - yStart < minOverlap) return kBadScale;

        auto itLo = std::lower_bound(featRows.begin(), featRows.end(), yStart);
        auto itHi = std::lower_bound(featRows.begin(), featRows.end(), yEnd);
        const int avail = static_cast<int>(itHi - itLo);
        if (avail < 5) return kBadScale;

        const int idxStep = std::max(1, avail / targetRows);
        badScratch_.clear();
        for (auto it = itLo; it < itHi; it += idxStep) {
            const int yPrev = *it;
            const int yCur = yPrev + shift;
            const uint8_t* pLum  = prev.lum.data() + static_cast<size_t>(yPrev) * prev.cols;
            const uint8_t* cLum  = cur.lum.data()  + static_cast<size_t>(yCur) * cur.cols;
            const uint8_t* cLumNext = (coarseFuzzy && yCur + 1 < botB)
                                    ? (cLum + cur.cols) : cLum;
            const uint8_t* pFeat = prev.feat.data() + static_cast<size_t>(yPrev) * prev.cols;
            const uint8_t* cFeat = cur.feat.data()  + static_cast<size_t>(yCur) * cur.cols;
            int bad = 0, total = 0;
            for (int c = c0; c < c1; c += colStep) {
                int d = std::abs(static_cast<int>(cLum[c]) - static_cast<int>(pLum[c]));
                if (coarseFuzzy && d > kMatchTol) {
                    // 粗搜覆盖相邻 1px 行，保证步长 2 永不跨过 1px 极细文字主峰
                    int d2 = std::abs(static_cast<int>(cLumNext[c]) - static_cast<int>(pLum[c]));
                    if (d2 < d) d = d2;
                }
                if (d > kMatchTol) {
                    ++bad;
                    ++total;
                } else if (cFeat[c] || pFeat[c]) {
                    ++total;
                }
            }
            if (total >= 3) {
                badScratch_.push_back(static_cast<uint16_t>((bad * kBadScale) / total));
            }
        }
        if (badScratch_.size() < 5) return kBadScale;
        return trimmedMeanFixed(badScratch_, dropPct);
    };

    // 粗搜：步长 2 + 相邻 1px 行包络，100% 覆盖任意整像素锐利文字位移（纯整型，约 0.5ms）
    struct Cand { int shift; int bad; };
    std::vector<Cand> fine;
    fine.reserve(48);
    auto testFine = [&](int s) {
        if (s < -maxShift || s > maxShift) return;
        for (const auto& f : fine) {
            if (f.shift == s) return;
        }
        fine.push_back({ s, evalShift(s, 72, 1, 25, false) });
    };

    std::vector<Cand> coarse;
    coarse.reserve(static_cast<size_t>(maxShift) + 4);
    for (int s = -maxShift; s <= maxShift; s += 2) {
        coarse.push_back({ s, evalShift(s, 28, 2, 22, true) });
    }
    const size_t topK = std::min<size_t>(16, coarse.size());
    std::partial_sort(coarse.begin(), coarse.begin() + static_cast<ptrdiff_t>(topK), coarse.end(),
                      [](const Cand& a, const Cand& b) { return a.bad < b.bad; });

    std::vector<int> seeds;
    for (size_t i = 0; i < topK; ++i) {
        bool tooClose = false;
        for (int s : seeds) {
            if (std::abs(s - coarse[i].shift) < 6) { tooClose = true; break; }
        }
        if (!tooClose) {
            seeds.push_back(coarse[i].shift);
            if (seeds.size() >= 6) break;
        }
    }
    seeds.push_back(0);
    if (haveHint && std::abs(hint) <= maxShift) seeds.push_back(hint);

    for (int center : seeds) {
        for (int d = -2; d <= 2; ++d) {
            testFine(center + d);
        }
    }
    if (fine.empty()) return st;

    auto scoreWithHint = [&](const Cand& c) {
        int sc = c.bad;
        if (haveHint && hint != 0) {
            if ((hint < 0 && c.shift > 0) || (hint > 0 && c.shift < 0)) sc += 15;
            sc += std::min(12, std::abs(c.shift - hint) / 25);
        }
        return sc;
    };
    std::sort(fine.begin(), fine.end(), [&](const Cand& a, const Cand& b) {
        return scoreWithHint(a) < scoreWithHint(b);
    });

    const Cand best = fine[0];
    int secondBad = kBadScale;
    for (size_t i = 1; i < fine.size(); ++i) {
        if (std::abs(fine[i].shift - best.shift) >= 6) {
            secondBad = fine[i].bad;
            break;
        }
    }

    st.shift = best.shift;
    st.confident = (best.bad <= kFineBadCap)
                && ((secondBad - best.bad >= kFineBadGap)
                    || (best.bad <= 72 && secondBad >= (best.bad * 8) / 5 + 20));
    return st;
}

int ScrollStitcher::canvasBadAt(const FrameProfile& cur, int frameTop, int rowStep, int colStep) const {
    const int topY = contentTop();
    const int botY = contentBottom();
    // 向上超出画布顶部（frameTop < 0）时，跳过画布固定顶栏 [0, topY)，仅在滚动内容区比对
    const int yStart = std::max(topY, topY - frameTop);
    const int yEnd   = std::min(botY, canvasH_ - frameTop);
    if (yEnd - yStart < std::max(12, (botY - topY) / 10)) return kBadScale;

    int c0 = 0, c1 = cur.cols;
    activeColRange(w_, cur.cols, cur.colStepX, c0, c1);

    badScratch_.clear();
    const size_t cStride = static_cast<size_t>(cols_);
    for (int y = yStart; y < yEnd; y += std::max(1, rowStep)) {
        const int cy = frameTop + y;
        const uint8_t* cLum  = canvasLum_.data()  + static_cast<size_t>(cy) * cStride;
        const uint8_t* cFeat = canvasFeat_.data() + static_cast<size_t>(cy) * cStride;
        const uint8_t* fLum  = cur.lum.data()     + static_cast<size_t>(y) * cStride;
        const uint8_t* fFeat = cur.feat.data()    + static_cast<size_t>(y) * cStride;
        int bad = 0, total = 0;
        for (int c = c0; c < c1; c += std::max(1, colStep)) {
            if (std::abs(static_cast<int>(fLum[c]) - static_cast<int>(cLum[c])) > kAnchorTol) {
                ++bad;
                ++total;
            } else if (fFeat[c] || cFeat[c]) {
                ++total;
            }
        }
        if (total >= 3) {
            badScratch_.push_back(static_cast<uint16_t>((bad * kBadScale) / total));
        }
    }
    if (badScratch_.size() < 5) return kBadScale;
    // 剔除最差 35% 行，屏蔽画布尾部可能暂留的上一帧渐变遮罩或悬浮按钮
    return trimmedMeanFixed(badScratch_, 35);
}

ScrollStitcher::Placed ScrollStitcher::scanAround(const FrameProfile& cur, int predicted, int win) const {
    Placed out{};
    const int contentH = std::max(1, contentBottom() - contentTop());
    const int minOverlap = std::max(12, contentH / 10);
    // 允许 frameTop 负到 -(contentH - minOverlap)，从而支持向上滚动时往画布顶部生长
    const int minTop = -(contentH - minOverlap);
    const int maxTop = std::max(0, canvasH_ - contentTop() - minOverlap);
    int lo = std::clamp(predicted - win, minTop, maxTop);
    int hi = std::clamp(predicted + win, minTop, maxTop);
    if (lo > hi) return out;

    struct Cand { int top; int bad; };
    std::vector<Cand> coarse;
    const int coarseStep = (hi - lo > 64) ? 4 : ((hi - lo > 24) ? 2 : 1);
    coarse.reserve(static_cast<size_t>((hi - lo) / coarseStep) + 2);
    const int ovEst = std::max(40, contentBottom() - contentTop());
    const int coarseRowStep = std::max(2, ovEst / 36);
    for (int t = lo; t <= hi; t += coarseStep) {
        coarse.push_back({ t, canvasBadAt(cur, t, coarseRowStep, 2) });
    }
    const size_t topK = std::min<size_t>(12, coarse.size());
    std::partial_sort(coarse.begin(), coarse.begin() + static_cast<ptrdiff_t>(topK), coarse.end(),
                      [](const Cand& a, const Cand& b) { return a.bad < b.bad; });

    std::vector<int> seeds;
    for (size_t i = 0; i < topK; ++i) {
        bool tooClose = false;
        for (int s : seeds) {
            if (std::abs(s - coarse[i].top) < 5) { tooClose = true; break; }
        }
        if (!tooClose) {
            seeds.push_back(coarse[i].top);
            if (seeds.size() >= 5) break;
        }
    }
    if (predicted >= lo && predicted <= hi) seeds.push_back(predicted);

    std::vector<Cand> fine;
    fine.reserve(seeds.size() * 7);
    const int fineRowStep = std::max(1, ovEst / 96);
    for (int center : seeds) {
        for (int d = -3; d <= 3; ++d) {
            int t = center + d;
            if (t < lo || t > hi) continue;
            bool dup = false;
            for (const auto& f : fine) {
                if (f.top == t) { dup = true; break; }
            }
            if (!dup) fine.push_back({ t, canvasBadAt(cur, t, fineRowStep, 1) });
        }
    }
    if (fine.empty()) return out;

    std::sort(fine.begin(), fine.end(), [&](const Cand& a, const Cand& b) {
        if (std::abs(a.bad - b.bad) > 8) return a.bad < b.bad;
        return std::abs(a.top - predicted) < std::abs(b.top - predicted);
    });

    const Cand best = fine[0];
    if (best.bad > kPlaceBadCap) return out;

    int secondBad = kBadScale;
    int secondTop = best.top;
    for (size_t i = 1; i < fine.size(); ++i) {
        if (std::abs(fine[i].top - best.top) >= 6) {
            secondBad = fine[i].bad;
            secondTop = fine[i].top;
            break;
        }
    }

    if (secondBad - best.bad < kTieEps && std::abs(secondTop - best.top) >= kTieSpan) {
        if (std::abs(best.top - predicted) <= 4 && best.bad <= 120) {
            out.ok = true;
            out.top = best.top;
        }
        return out;
    }

    if (secondBad - best.bad >= kPlaceGap
        || (best.bad <= 82 && std::abs(best.top - predicted) <= 4)) {
        out.ok = true;
        out.top = best.top;
    }
    return out;
}

void ScrollStitcher::growDown(const uint8_t* frame, const FrameProfile& cur) {
    const int cTop = contentTop();
    const int cBot = contentBottom();
    const int contentH = std::max(1, cBot - cTop);
    const int targetBottom = pos_ + cBot;
    if (targetBottom <= cTop) return;

    const int oldH = canvasH_;
    int grow = std::max(0, targetBottom - canvasH_);
    const int newH = std::min(maxRows_, std::max(canvasH_, targetBottom));
    if (newH > canvasH_) {
        canvas_.resize(static_cast<size_t>(newH) * rowBytes_);
        canvasLum_.resize(static_cast<size_t>(newH) * static_cast<size_t>(cols_));
        canvasFeat_.resize(static_cast<size_t>(newH) * static_cast<size_t>(cols_));
        canvasStatic_.resize(static_cast<size_t>(newH) * static_cast<size_t>(maskCols_), 0);
        canvasH_ = newH;
        if (fixedBottom_ > 0) bottomBarTrimmed_ = true;
    }
    if (canvasH_ >= maxRows_) full_ = true;

    // 深度覆盖式追加（覆盖高达 2/3 内容高度），用当前帧中上部纯净像素彻底洗净底部悬浮按钮与渐变遮罩；
    // 同时对画布已有行跳过当前帧检测到的静态悬浮物（如桌面输入法条），杜绝覆写制造叠影
    int crop = std::clamp(std::max((contentH * 2) / 3, contentH / 3 + grow), 1, contentH);
    int srcStart = cBot - crop;
    int dstStart = pos_ + srcStart;
    if (dstStart < cTop) {
        int delta = cTop - dstStart;
        srcStart += delta;
        dstStart = cTop;
    }
    int copyRows = std::min(cBot - srcStart, canvasH_ - dstStart);
    if (copyRows <= 0) return;

    const size_t mStride = static_cast<size_t>(maskCols_);
    const size_t cStride = static_cast<size_t>(cols_);
    for (int r = 0; r < copyRows; ++r) {
        const int sy = srcStart + r;
        const int dy = dstStart + r;
        const bool isNewRow = (dy >= oldH);
        const uint8_t* fMask = frameStatic_.data() + static_cast<size_t>(sy) * mStride;
        uint8_t* cMask = canvasStatic_.data() + static_cast<size_t>(dy) * mStride;
        if (isNewRow) {
            std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_,
                        frame + static_cast<size_t>(sy) * rowBytes_,
                        rowBytes_);
            std::memcpy(cMask, fMask, mStride);
            syncCanvasCache(dy, sy, 1, cur);
        } else {
            bool anyStatic = false;
            for (int bx = 0; bx < maskCols_; ++bx) {
                if (fMask[bx]) { anyStatic = true; break; }
            }
            if (!anyStatic) {
                std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_,
                            frame + static_cast<size_t>(sy) * rowBytes_,
                            rowBytes_);
                std::fill(cMask, cMask + mStride, static_cast<uint8_t>(0));
                syncCanvasCache(dy, sy, 1, cur);
            } else {
                for (int bx = 0; bx < maskCols_; ++bx) {
                    if (!fMask[bx]) {
                        const int x0 = bx * 8;
                        const int x1 = std::min(w_, x0 + 8);
                        std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                    frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                    static_cast<size_t>(x1 - x0) * 4);
                        cMask[bx] = 0;
                    }
                }
                uint8_t* dstLum = canvasLum_.data() + static_cast<size_t>(dy) * cStride;
                uint8_t* dstFeat = canvasFeat_.data() + static_cast<size_t>(dy) * cStride;
                const uint8_t* srcLum = cur.lum.data() + static_cast<size_t>(sy) * cStride;
                const uint8_t* srcFeat = cur.feat.data() + static_cast<size_t>(sy) * cStride;
                for (int c = 0; c < cols_; ++c) {
                    int bx = cur.sampleX(c) / 8;
                    if (bx < maskCols_ && !fMask[bx]) {
                        dstLum[c] = srcLum[c];
                        dstFeat[c] = srcFeat[c];
                    }
                }
            }
        }
    }
    dirtyFromRow_ = std::min(dirtyFromRow_, dstStart);
    cleanStaticCellsInCanvas(frame, cur);
}

void ScrollStitcher::growUp(const uint8_t* frame, const FrameProfile& cur) {
    const int cTop = contentTop();
    const int cBot = contentBottom();
    const int contentH = std::max(1, cBot - cTop);

    // 向上滚动超出当前画布顶部（pos_ < 0）时，保留固定顶栏 [0, cTop) 不动，
    // 将原有滚动内容 [cTop, canvasH_) 整体下移 grow 行，腾出顶部空间拼接新内容
    int grow = 0;
    if (pos_ < 0) {
        const int want = -pos_;
        grow = std::min(want, std::max(0, maxRows_ - canvasH_));
        if (grow > 0) {
            const int oldH = canvasH_;
            const int newH = oldH + grow;
            canvas_.resize(static_cast<size_t>(newH) * rowBytes_);
            canvasLum_.resize(static_cast<size_t>(newH) * static_cast<size_t>(cols_));
            canvasFeat_.resize(static_cast<size_t>(newH) * static_cast<size_t>(cols_));
            canvasStatic_.resize(static_cast<size_t>(newH) * static_cast<size_t>(maskCols_), 0);

            const int moveRows = std::max(0, oldH - cTop);
            if (moveRows > 0) {
                std::memmove(canvas_.data() + static_cast<size_t>(cTop + grow) * rowBytes_,
                             canvas_.data() + static_cast<size_t>(cTop) * rowBytes_,
                             static_cast<size_t>(moveRows) * rowBytes_);
                const size_t cStride = static_cast<size_t>(cols_);
                std::memmove(canvasLum_.data() + static_cast<size_t>(cTop + grow) * cStride,
                             canvasLum_.data() + static_cast<size_t>(cTop) * cStride,
                             static_cast<size_t>(moveRows) * cStride);
                std::memmove(canvasFeat_.data() + static_cast<size_t>(cTop + grow) * cStride,
                             canvasFeat_.data() + static_cast<size_t>(cTop) * cStride,
                             static_cast<size_t>(moveRows) * cStride);
                const size_t mStride = static_cast<size_t>(maskCols_);
                std::memmove(canvasStatic_.data() + static_cast<size_t>(cTop + grow) * mStride,
                             canvasStatic_.data() + static_cast<size_t>(cTop) * mStride,
                             static_cast<size_t>(moveRows) * mStride);
            }
            canvasH_ = newH;
            pos_ += grow;
            predicted_ += grow;
        }
        if (canvasH_ >= maxRows_) full_ = true;
    }

    // 同步刷新最新固定顶栏（若存在），保持顶栏清晰
    if (cTop > 0 && cTop <= canvasH_) {
        std::memcpy(canvas_.data(), frame, static_cast<size_t>(cTop) * rowBytes_);
        syncCanvasCache(0, 0, cTop, cur);
    }

    // 向上滚动时新内容在顶部 [cTop, cTop + grow)，下方已是前面写入的纯净画布：
    // 仅写入新露出的顶部行 + 顶部极小平滑缓冲带（<=24px），严禁拿视口中下部覆盖画布，
    // 并跳过静态悬浮物（如桌面搜狗输入法状态栏）彻底杜绝向上滚动反复叠影！
    const int margin = std::min(contentH / 8, 24);
    const int writeRows = std::clamp(grow + margin, 1, contentH);
    int srcStart = cTop;
    int dstStart = pos_ + srcStart;
    if (dstStart < cTop) {
        int delta = cTop - dstStart;
        srcStart += delta;
        dstStart = cTop;
    }
    int maxSrcEnd = std::min(cBot, cTop + writeRows);
    int copyRows = std::min(maxSrcEnd - srcStart, canvasH_ - dstStart);

    const size_t mStride = static_cast<size_t>(maskCols_);
    const size_t cStride = static_cast<size_t>(cols_);
    for (int r = 0; r < copyRows; ++r) {
        const int sy = srcStart + r;
        const int dy = dstStart + r;
        const bool isNewRow = (dy < cTop + grow);
        const uint8_t* fMask = frameStatic_.data() + static_cast<size_t>(sy) * mStride;
        uint8_t* cMask = canvasStatic_.data() + static_cast<size_t>(dy) * mStride;
        if (isNewRow) {
            std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_,
                        frame + static_cast<size_t>(sy) * rowBytes_,
                        rowBytes_);
            std::memcpy(cMask, fMask, mStride);
            syncCanvasCache(dy, sy, 1, cur);
        } else {
            for (int bx = 0; bx < maskCols_; ++bx) {
                if (!fMask[bx]) {
                    const int x0 = bx * 8;
                    const int x1 = std::min(w_, x0 + 8);
                    std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                static_cast<size_t>(x1 - x0) * 4);
                    cMask[bx] = 0;
                }
            }
            uint8_t* dstLum = canvasLum_.data() + static_cast<size_t>(dy) * cStride;
            uint8_t* dstFeat = canvasFeat_.data() + static_cast<size_t>(dy) * cStride;
            const uint8_t* srcLum = cur.lum.data() + static_cast<size_t>(sy) * cStride;
            const uint8_t* srcFeat = cur.feat.data() + static_cast<size_t>(sy) * cStride;
            for (int c = 0; c < cols_; ++c) {
                int bx = cur.sampleX(c) / 8;
                if (bx < maskCols_ && !fMask[bx]) {
                    dstLum[c] = srcLum[c];
                    dstFeat[c] = srcFeat[c];
                }
            }
        }
    }
    dirtyFromRow_ = (grow > 0) ? 0 : std::min(dirtyFromRow_, dstStart);

    // 当原本被静态悬浮物（如输入法条）挡住的内容往下滚出悬浮区后，立即用纯净像素将其彻底洗净
    cleanStaticCellsInCanvas(frame, cur);
}

void ScrollStitcher::updateBands(const Step& s) {
    if (!s.confident || std::abs(s.shift) < 4) return;

    if (s.topIsBar && s.staticTop >= 6) {
        if (std::abs(s.staticTop - candTop_) <= 2) ++topHits_;
        else { candTop_ = s.staticTop; topHits_ = 1; }
        topMiss_ = 0;
        fixedTop_ = candTop_;
    } else if (fixedTop_ > 0 && ++topMiss_ >= 3) {
        fixedTop_ = candTop_ = topHits_ = topMiss_ = 0;
    }

    if (s.bottomIsBar && s.staticBottom >= 6) {
        if (std::abs(s.staticBottom - candBottom_) <= 2) ++bottomHits_;
        else { candBottom_ = s.staticBottom; bottomHits_ = 1; }
        bottomMiss_ = 0;
        int prevFixed = fixedBottom_;
        fixedBottom_ = candBottom_;
        // 仅在向下滚动时暂扣固定底栏（向上滚动时画布最末尾本就是首帧的真实底栏，不可误删）
        if (prevFixed == 0 && s.shift < 0 && canvasH_ > pos_ + contentBottom() && canvasH_ <= pos_ + h_) {
            truncateRows(pos_ + contentBottom());
            bottomBarTrimmed_ = true;
        }
    } else if (fixedBottom_ > 0 && ++bottomMiss_ >= 3) {
        fixedBottom_ = candBottom_ = bottomHits_ = bottomMiss_ = 0;
    }
}

void ScrollStitcher::setBaseline(FrameProfile&& cur, const uint8_t* frame) {
    prev_ = std::move(cur);
    std::memcpy(prevPixels_.data(), frame, static_cast<size_t>(h_) * rowBytes_);
}

bool ScrollStitcher::feedFrame(const uint32_t* bgraTopDown) {
    if (w_ <= 0 || h_ <= 0 || !bgraTopDown) return false;
    const auto* frame = reinterpret_cast<const uint8_t*>(bgraTopDown);

    FrameProfile cur;
    cur.build(frame, w_, h_);

    if (first_) {
        first_ = false;
        canvasH_ = h_;
        canvas_.resize(static_cast<size_t>(canvasH_) * rowBytes_);
        canvasLum_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(cols_));
        canvasFeat_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(cols_));
        canvasStatic_.assign(static_cast<size_t>(canvasH_) * static_cast<size_t>(maskCols_), 0);
        std::fill(frameStatic_.begin(), frameStatic_.end(), static_cast<uint8_t>(0));
        std::memcpy(canvas_.data(), frame, static_cast<size_t>(h_) * rowBytes_);
        syncCanvasCache(0, 0, h_, cur);
        pos_ = predicted_ = dirtyFromRow_ = 0;
        tailRefreshed_ = true;
        setBaseline(std::move(cur), frame);
        return true;
    }

    if (cur.sameAs(prev_)) return false;

    cur.markChanged(prev_);
    Step st = matchStep(prev_, cur, lastShift_, haveShift_);

    if (st.confident && st.shift == 0) {
        setBaseline(std::move(cur), frame);
        return false;
    }

    if (st.confident) {
        updateBands(st);
        const int deltaPos = -st.shift;
        const int candPos = predicted_ + deltaPos;

        // 极速快校验：高置信度帧间位移直接核验 candPos ± 2px（仅 5 点，<0.1ms），命中即免除大范围搜索
        const int contentH = std::max(1, contentBottom() - contentTop());
        const int minOverlap = std::max(12, contentH / 10);
        const int minTop = -(contentH - minOverlap);
        const int maxTop = std::max(0, canvasH_ - contentTop() - minOverlap);

        Placed pl{};
        int bestTop = candPos;
        int bestBad = kBadScale;
        const int quickRowStep = std::max(1, contentH / 80);
        for (int d = -2; d <= 2; ++d) {
            int t = candPos + d;
            if (t < minTop || t > maxTop) continue;
            int b = canvasBadAt(cur, t, quickRowStep, 1);
            if (b < bestBad) { bestBad = b; bestTop = t; }
        }
        if (bestBad <= 155) {
            pl.ok = true;
            pl.top = bestTop;
        } else {
            int searchWin = std::clamp(std::abs(deltaPos) / 6 + 12, 12, 48);
            pl = scanAround(cur, candPos, searchWin);
        }

        if (pl.ok) {
            const int prevPos = pos_;
            detectStaticOverlay(frame, st.shift, prevPos);
            pos_ = predicted_ = pl.top;
            lastShift_ = st.shift;
            haveShift_ = true;
            lostMotion_ = 0;
            lost_ = false;
            tailRefreshed_ = false;
            if (pos_ < 0 || deltaPos < 0) growUp(frame, cur);
            else growDown(frame, cur);
            setBaseline(std::move(cur), frame);
            return true;
        }

        if (deltaPos > 0 && candPos > pos_ && candPos <= maxTop) {
            const int prevPos = pos_;
            detectStaticOverlay(frame, st.shift, prevPos);
            pos_ = predicted_ = std::max(0, candPos);
            lastShift_ = st.shift;
            haveShift_ = true;
            lostMotion_ = 0;
            lost_ = false;
            tailRefreshed_ = false;
            growDown(frame, cur);
            setBaseline(std::move(cur), frame);
            return true;
        }
        if (deltaPos < 0 && candPos < pos_ && candPos >= minTop) {
            const int prevPos = pos_;
            detectStaticOverlay(frame, st.shift, prevPos);
            pos_ = predicted_ = candPos;
            lastShift_ = st.shift;
            haveShift_ = true;
            lostMotion_ = 0;
            lost_ = false;
            tailRefreshed_ = false;
            growUp(frame, cur);
            setBaseline(std::move(cur), frame);
            return true;
        }
    }

    // 帧间位移置信度不足时，在受限窗口内尝试重定位到画布（微回滚即可瞬时无缝接回）
    Placed recovered = scanAround(cur, predicted_, std::min(canvasH_, std::max(h_ * 2, 320)));
    if (recovered.ok) {
        int prevPos = pos_;
        pos_ = predicted_ = recovered.top;
        lostMotion_ = 0;
        lost_ = false;
        tailRefreshed_ = false;
        if (pos_ >= prevPos) growDown(frame, cur);
        else growUp(frame, cur);
        setBaseline(std::move(cur), frame);
        return true;
    }

    // 失配时不覆盖已对齐基准帧 prev_，保持干净等待回滚接回
    if (++lostMotion_ >= kRelocalizeLimit) {
        lost_ = true;
    }
    return true;
}

bool ScrollStitcher::refreshTail(const uint32_t* bgraTopDown) {
    if (first_ || lost_ || tailRefreshed_ || !bgraTopDown || canvasH_ < h_) return false;
    const auto* frame = reinterpret_cast<const uint8_t*>(bgraTopDown);

    FrameProfile cur;
    cur.build(frame, w_, h_);
    int bestTop = pos_;
    int bestBad = kBadScale;
    const int rowStep = std::max(1, (contentBottom() - contentTop()) / 96);
    for (int d = -2; d <= 2; ++d) {
        int t = pos_ + d;
        if (t < 0 || t + contentTop() >= canvasH_) continue;
        int b = canvasBadAt(cur, t, rowStep, 1);
        if (b < bestBad) { bestBad = b; bestTop = t; }
    }
    if (bestBad > 184) {
        tailRefreshed_ = true;
        return false;
    }

    pos_ = predicted_ = bestTop;
    const int cTop = contentTop();
    const int cBot = contentBottom();
    int dstStart = pos_ + cTop;
    int copyRows = std::min(cBot - cTop, canvasH_ - dstStart);
    if (copyRows > 0 && dstStart >= 0) {
        const size_t mStride = static_cast<size_t>(maskCols_);
        const size_t cStride = static_cast<size_t>(cols_);
        for (int r = 0; r < copyRows; ++r) {
            const int sy = cTop + r;
            const int dy = dstStart + r;
            const uint8_t* fMask = frameStatic_.data() + static_cast<size_t>(sy) * mStride;
            uint8_t* cMask = canvasStatic_.data() + static_cast<size_t>(dy) * mStride;
            for (int bx = 0; bx < maskCols_; ++bx) {
                // 静止刷新跳过屏幕固定悬浮物格，避免停稳瞬间把桌面输入法条又印进画布
                if (!fMask[bx]) {
                    const int x0 = bx * 8;
                    const int x1 = std::min(w_, x0 + 8);
                    std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                static_cast<size_t>(x1 - x0) * 4);
                    cMask[bx] = 0;
                }
            }
            uint8_t* dstLum = canvasLum_.data() + static_cast<size_t>(dy) * cStride;
            uint8_t* dstFeat = canvasFeat_.data() + static_cast<size_t>(dy) * cStride;
            const uint8_t* srcLum = cur.lum.data() + static_cast<size_t>(sy) * cStride;
            const uint8_t* srcFeat = cur.feat.data() + static_cast<size_t>(sy) * cStride;
            for (int c = 0; c < cols_; ++c) {
                int bx = cur.sampleX(c) / 8;
                if (bx < maskCols_ && !fMask[bx]) {
                    dstLum[c] = srcLum[c];
                    dstFeat[c] = srcFeat[c];
                }
            }
        }
        dirtyFromRow_ = std::min(dirtyFromRow_, dstStart);
    }
    tailRefreshed_ = true;
    setBaseline(std::move(cur), frame);
    return true;
}

void ScrollStitcher::finish() {
    if (first_ || lost_ || prevPixels_.empty() || canvasH_ <= 0) return;
    int rest = canvasH_ - pos_;
    if (rest >= 0 && rest < h_) {
        int add = std::min(h_ - rest, maxRows_ - canvasH_);
        if (add > 0) {
            int oldH = canvasH_;
            canvasH_ += add;
            canvas_.resize(static_cast<size_t>(canvasH_) * rowBytes_);
            canvasLum_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(cols_));
            canvasFeat_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(cols_));
            canvasStatic_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(maskCols_), 0);
            std::memcpy(canvas_.data() + static_cast<size_t>(oldH) * rowBytes_,
                        prevPixels_.data() + static_cast<size_t>(rest) * rowBytes_,
                        static_cast<size_t>(add) * rowBytes_);
            syncCanvasCache(oldH, rest, add, prev_);
            dirtyFromRow_ = std::min(dirtyFromRow_, oldH);
            full_ = (canvasH_ >= maxRows_);
            bottomBarTrimmed_ = false;
        }
    } else if (bottomBarTrimmed_ && fixedBottom_ > 0) {
        // 先下滚（暂扣底栏）后上滚结束时，把固定底栏优雅补回到画布最末尾
        int add = std::min(fixedBottom_, maxRows_ - canvasH_);
        if (add > 0) {
            int srcStart = h_ - add;
            int oldH = canvasH_;
            canvasH_ += add;
            canvas_.resize(static_cast<size_t>(canvasH_) * rowBytes_);
            canvasLum_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(cols_));
            canvasFeat_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(cols_));
            canvasStatic_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(maskCols_), 0);
            std::memcpy(canvas_.data() + static_cast<size_t>(oldH) * rowBytes_,
                        prevPixels_.data() + static_cast<size_t>(srcStart) * rowBytes_,
                        static_cast<size_t>(add) * rowBytes_);
            syncCanvasCache(oldH, srcStart, add, prev_);
            dirtyFromRow_ = std::min(dirtyFromRow_, oldH);
            full_ = (canvasH_ >= maxRows_);
            bottomBarTrimmed_ = false;
        }
    }
}

ImageBuffer ScrollStitcher::snapshotImage() const {
    ImageBuffer out;
    if (canvas_.empty() || w_ <= 0 || canvasH_ <= 0) return out;
    out.width = w_;
    out.height = canvasH_;
    const size_t bytes = static_cast<size_t>(canvasH_) * rowBytes_;
    out.pixels.resize(bytes);
    std::memcpy(out.pixels.data(), canvas_.data(), bytes);
    for (size_t i = 3; i < bytes; i += 4) out.pixels[i] = 255;
    return out;
}

// ==================== ScrollCaptureSession ====================

HWND ScrollCaptureSession::createAuxWindow(DWORD exStyle, int x, int y, int w, int h) {
    HWND wnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | exStyle,
        kScrollClass, L"YGShot Scroll",
        WS_POPUP,
        x, y, w, h,
        nullptr, nullptr, hInst_, this);
    if (wnd) {
        // WDA_EXCLUDEFROMCAPTURE (0x11)：保证边框/预览条/控制条绝不会被 BitBlt 录进长截图
        SetWindowDisplayAffinity(wnd, 0x11);
        if (exStyle & WS_EX_LAYERED) {
            SetLayeredWindowAttributes(wnd, 0, 255, LWA_ALPHA);
        }
    }
    return wnd;
}

void ScrollCaptureSession::setHotkeys(bool enable) {
    if (!barHwnd_) return;
    if (enable) {
        RegisterHotKey(barHwnd_, kHkCancel, 0, VK_ESCAPE);
        RegisterHotKey(barHwnd_, kHkDone, 0, VK_RETURN);
    } else {
        UnregisterHotKey(barHwnd_, kHkCancel);
        UnregisterHotKey(barHwnd_, kHkDone);
    }
}

bool ScrollCaptureSession::start(HINSTANCE hInst, HWND ownerMsgHwnd, RECT screenRect, ScrollCallbacks cb) {
    cancel();
    int w = rectW(screenRect);
    int h = rectH(screenRect);
    if (w < 32 || h < 32) return false;

    hInst_ = hInst;
    ownerMsgHwnd_ = ownerMsgHwnd;
    cb_ = std::move(cb);
    screenRc_ = screenRect;
    dpi_ = getDpiScaleForPoint(POINT{ (screenRect.left + screenRect.right) / 2,
                                      (screenRect.top + screenRect.bottom) / 2 });
    hoverBtn_ = downBtn_ = -1;
    quietTicks_ = 0;
    autoScroll_ = false;
    autoIdleTicks_ = 0;
    ocrBusy_ = false;
    readingOcr_ = false;
    ocrSeq_++;

    if (!stitcher_.init(w, h)) {
        cancel();
        return false;
    }

    // 创建复用的 32bpp 自顶向下抓取 DIB
    HDC scr = GetDC(nullptr);
    shotDc_ = CreateCompatibleDC(scr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    shotBmp_ = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, scr);
    if (!shotDc_ || !shotBmp_ || !bits) {
        cancel();
        return false;
    }
    shotOldBmp_ = SelectObject(shotDc_, shotBmp_);
    shotBits_ = static_cast<uint32_t*>(bits);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kScrollClass;
    RegisterClassExW(&wc);

    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromRect(&screenRc_, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& mon = mi.rcMonitor;

    const int borderT = std::max(px(2.5f), 2);
    const int gap = borderT + px(6.0f);

    active_ = true;

    // 1) 镂空边框窗（完全鼠标穿透，滚轮直达底层应用）
    frameHwnd_ = createAuxWindow(WS_EX_LAYERED | WS_EX_TRANSPARENT,
                                 screenRc_.left - borderT, screenRc_.top - borderT,
                                 w + 2 * borderT, h + 2 * borderT);
    if (frameHwnd_) {
        HRGN outer = CreateRectRgn(0, 0, w + 2 * borderT, h + 2 * borderT);
        HRGN inner = CreateRectRgn(borderT, borderT, borderT + w, borderT + h);
        CombineRgn(outer, outer, inner, RGN_DIFF);
        DeleteObject(inner);
        SetWindowRgn(frameHwnd_, outer, FALSE);
    }

    // 2) 右侧（或左侧）实时长图缩略图预览条
    tw_ = std::clamp(w / 5, px(96.0f), px(180.0f));
    int vx = screenRc_.right + gap;
    if (vx + tw_ > mon.right - 4) vx = screenRc_.left - gap - tw_;
    if (vx >= mon.left + 4 && tw_ < w) {
        tcap_ = static_cast<int>((static_cast<int64_t>(stitcher_.maxRows()) * tw_) / w) + 2;
        trows_ = 0;
        thumb_.assign(static_cast<size_t>(tcap_) * static_cast<size_t>(tw_), 0);
        viewHwnd_ = createAuxWindow(WS_EX_LAYERED | WS_EX_TRANSPARENT, vx, screenRc_.top, tw_, h);
        if (!viewHwnd_) {
            tw_ = 0;
            thumb_.clear();
        }
    } else {
        tw_ = 0;
    }

    // 3) 底部置顶不抢焦点控制条
    barW_ = px(185.0f) + BtCount * px(34.0f) + px(14.0f);
    barH_ = px(38.0f);
    int bx = std::clamp<int>(screenRc_.right - barW_, mon.left + 6, std::max<int>(mon.left + 6, mon.right - barW_ - 6));
    int by = screenRc_.bottom + gap;
    if (by + barH_ > mon.bottom - 6) {
        by = (screenRc_.top - gap - barH_ >= mon.top + 6)
           ? (screenRc_.top - gap - barH_)
           : (screenRc_.bottom - barH_ - px(6.0f));
    }
    barHwnd_ = createAuxWindow(0, bx, by, barW_, barH_);
    if (!barHwnd_) {
        cancel();
        return false;
    }

    int cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(barHwnd_, 33, &cornerPref, sizeof(cornerPref));
    setHotkeys(true);

    for (HWND wnd : { frameHwnd_, viewHwnd_, barHwnd_ }) {
        if (wnd) ShowWindow(wnd, SW_SHOWNOACTIVATE);
    }

    // 140ms 后抓第一帧，确保原截图覆盖窗已彻底从桌面消失
    SetTimer(barHwnd_, kTimerGrab, 140, nullptr);
    return true;
}

void ScrollCaptureSession::cancel() {
    if (!active_ && !frameHwnd_ && !viewHwnd_ && !barHwnd_ && !shotDc_) return;
    active_ = false;
    autoScroll_ = false;
    ocrBusy_ = false;
    readingOcr_ = false;
    ocrSeq_++;

    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerGrab);
        KillTimer(barHwnd_, kTimerAutoScroll);
        setHotkeys(false);
    }
    closeOcrResultPanel();

    for (HWND* p : { &frameHwnd_, &viewHwnd_, &barHwnd_ }) {
        if (*p) {
            HWND h = *p;
            *p = nullptr;
            DestroyWindow(h);
        }
    }

    if (shotDc_) {
        if (shotOldBmp_) SelectObject(shotDc_, shotOldBmp_);
        DeleteDC(shotDc_);
        shotDc_ = nullptr;
        shotOldBmp_ = nullptr;
    }
    if (shotBmp_) {
        DeleteObject(shotBmp_);
        shotBmp_ = nullptr;
    }
    shotBits_ = nullptr;

    stitcher_.reset();
    thumb_.clear();
    thumb_.shrink_to_fit();
    tw_ = trows_ = tcap_ = 0;

    if (cb_.onClosed) {
        auto fn = std::move(cb_.onClosed);
        cb_ = {};
        fn();
    }
}

bool ScrollCaptureSession::grabFrame() {
    if (!shotDc_ || !shotBits_) return false;

    // 若底部控制条未侵入选区，优先走 DXGI 局部高速非阻塞通道（60FPS 无撕裂，静止帧零拷贝直接跳过）
    bool barOverlaps = false;
    if (barHwnd_) {
        RECT barRc{}, inter{};
        if (GetWindowRect(barHwnd_, &barRc) && IntersectRect(&inter, &barRc, &screenRc_)) {
            barOverlaps = true;
        }
    }
    if (!barOverlaps) {
        bool updated = false;
        if (DxgiCapturer::instance().captureRectToBgra(
                screenRc_, shotBits_, stitcher_.isFirst() ? nullptr : &updated)) {
            return stitcher_.isFirst() || updated;
        }
    }

    HDC scr = GetDC(nullptr);
    if (!scr) return false;
    BOOL ok = BitBlt(shotDc_, 0, 0, stitcher_.width(), stitcher_.frameHeight(),
                     scr, screenRc_.left, screenRc_.top, SRCCOPY | CAPTUREBLT);
    if (!ok) {
        ok = BitBlt(shotDc_, 0, 0, stitcher_.width(), stitcher_.frameHeight(),
                    scr, screenRc_.left, screenRc_.top, SRCCOPY);
    }
    ReleaseDC(nullptr, scr);
    return ok != FALSE;
}

void ScrollCaptureSession::updateThumb() {
    if (tw_ <= 0 || thumb_.empty()) return;
    int w = stitcher_.width();
    int rows = stitcher_.rows();
    const uint32_t* canvas = stitcher_.canvasData();
    if (!canvas) return;

    int maxThumbRow = (rows * tw_) / w;
    if (trows_ > maxThumbRow) trows_ = maxThumbRow;
    // 深度覆盖改写了画布下部时，回退缩略图生成游标，确保预览条实时同步洗净重影
    int dirty = stitcher_.dirtyFromRow();
    if (dirty < rows) {
        int drow = (dirty * tw_) / w;
        if (drow < trows_) trows_ = drow;
    }

    for (; trows_ < tcap_ && ((trows_ + 1) * w) / tw_ <= rows; ++trows_) {
        int y0 = (trows_ * w) / tw_;
        int y1 = ((trows_ + 1) * w) / tw_;
        uint32_t* d = thumb_.data() + static_cast<size_t>(trows_) * tw_;
        for (int x = 0; x < tw_; ++x) {
            int xa = (x * w) / tw_;
            int xb = ((x + 1) * w) / tw_;
            unsigned b = 0, g = 0, r = 0;
            unsigned cnt = static_cast<unsigned>(std::max(1, (xb - xa) * (y1 - y0)));
            for (int y = y0; y < y1; ++y) {
                const uint32_t* row = canvas + static_cast<size_t>(y) * w;
                for (int i = xa; i < xb; ++i) {
                    uint32_t v = row[i];
                    b += v & 0xFF;
                    g += (v >> 8) & 0xFF;
                    r += (v >> 16) & 0xFF;
                }
            }
            d[x] = ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
        }
    }
    stitcher_.clearDirtyRow();
}

void ScrollCaptureSession::onTick() {
    if (!active_) return;
    if (readingOcr_) {
        if (!isOcrResultPanelOpen()) {
            readingOcr_ = false;
            setHotkeys(true);
            SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
            InvalidateRect(barHwnd_, nullptr, FALSE);
        }
        return;
    }

    // 16ms 级即时检测鼠标移出选区：一旦移出立刻停止自动滚动，彻底无抢鼠标感
    if (autoScroll_) {
        POINT cur{};
        GetCursorPos(&cur);
        if (!PtInRect(&screenRc_, cur)) {
            autoScroll_ = false;
            KillTimer(barHwnd_, kTimerAutoScroll);
            InvalidateRect(barHwnd_, nullptr, FALSE);
        }
    }

    bool wasFirst = stitcher_.isFirst();
    bool wasLost = stitcher_.isLost();
    int prevRows = stitcher_.rows();
    int prevPos = stitcher_.pos();

    bool frameReady = grabFrame();
    if (!frameReady || !stitcher_.feedFrame(shotBits_)) {
        ++quietTicks_;
        if (quietTicks_ == kTailRefreshTick && !stitcher_.isFirst() && !stitcher_.isLost()) {
            // 停稳 ~100ms 后用清晰静止帧刷新尾部，消除快速滚动运动模糊
            if (frameReady && stitcher_.refreshTail(shotBits_)) {
                updateThumb();
                if (viewHwnd_) InvalidateRect(viewHwnd_, nullptr, FALSE);
            }
        }
        if (quietTicks_ == kQuietSlowAfter) {
            SetTimer(barHwnd_, kTimerGrab, kTickQuietMs, nullptr);
        }
        return;
    }

    if (quietTicks_ >= kQuietSlowAfter || wasFirst) {
        SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
    }
    quietTicks_ = 0;

    if (stitcher_.rows() > prevRows) {
        autoIdleTicks_ = 0;
    }
    if (autoScroll_ && (stitcher_.isLost() || stitcher_.isFull())) {
        autoScroll_ = false;
        KillTimer(barHwnd_, kTimerAutoScroll);
    }

    bool hadDirty = (stitcher_.dirtyFromRow() < stitcher_.rows());
    updateThumb();
    if (viewHwnd_ && (hadDirty || prevRows != stitcher_.rows() || prevPos != stitcher_.pos() || wasLost != stitcher_.isLost())) {
        InvalidateRect(viewHwnd_, nullptr, FALSE);
    }
    if (prevRows != stitcher_.rows() || wasLost != stitcher_.isLost() || wasFirst) {
        InvalidateRect(barHwnd_, nullptr, FALSE);
    }
}

void ScrollCaptureSession::onAutoScrollTick() {
    if (!active_ || !autoScroll_ || readingOcr_) return;
    if (stitcher_.isFull() || stitcher_.isLost()) {
        autoScroll_ = false;
        KillTimer(barHwnd_, kTimerAutoScroll);
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }
    // 绝不再次拉扯光标：用户一旦把鼠标移出选区（包括移向底部控制条），立即自动停止滚动，彻底杜绝抢鼠标
    POINT cur{};
    GetCursorPos(&cur);
    if (!PtInRect(&screenRc_, cur)) {
        autoScroll_ = false;
        KillTimer(barHwnd_, kTimerAutoScroll);
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }
    if (++autoIdleTicks_ > 8) {
        // 连续 8 拍真实滚动无新内容（已滚到底部），自动停止
        autoScroll_ = false;
        KillTimer(barHwnd_, kTimerAutoScroll);
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    // 按选区高度自适应滚轮步长，保证矮选区不会一次滚过头、高选区滚动足够流畅
    int fh = stitcher_.frameHeight();
    int wheelStep = (fh < 380) ? -120 : ((fh < 680) ? -180 : -240);
    in.mi.mouseData = static_cast<DWORD>(wheelStep);
    SendInput(1, &in, sizeof(in));
}

RECT ScrollCaptureSession::buttonRect(int idx) const {
    int bw = px(30.0f);
    int gap = px(4.0f);
    int stride = bw + gap;
    int x = barW_ - px(8.0f) - (BtCount - idx) * stride + gap;
    int y = (barH_ - px(28.0f)) / 2;
    return RECT{ x, y, x + bw, y + px(28.0f) };
}

int ScrollCaptureSession::hitButton(POINT pt) const {
    for (int i = 0; i < BtCount; ++i) {
        RECT r = buttonRect(i);
        if (PtInRect(&r, pt)) return i;
    }
    return -1;
}

void ScrollCaptureSession::drawBar(HDC dc) {
    RECT rc{ 0, 0, barW_, barH_ };
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, barW_, barH_);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(30, 41, 59));
    HBRUSH border = CreateSolidBrush(RGB(71, 85, 105));
    FillRect(mem, &rc, bg);
    FrameRect(mem, &rc, border);
    DeleteObject(bg);
    DeleteObject(border);

    HFONT font = CreateFontW(-px(13.0f), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(mem, font);
    SetBkMode(mem, TRANSPARENT);

    // 左侧状态文字
    wchar_t status[96]{};
    COLORREF statusCol = RGB(226, 232, 240);
    if (ocrBusy_) {
        lstrcpynW(status, tr(StrId::ScrollStatusOcr), ARRAYSIZE(status));
        statusCol = RGB(56, 189, 248);
    } else if (stitcher_.isLost()) {
        lstrcpynW(status, tr(StrId::ScrollStatusTooFast), ARRAYSIZE(status));
        statusCol = RGB(251, 191, 36);
    } else if (stitcher_.isFull()) {
        swprintf_s(status, tr(StrId::ScrollStatusLimitFmt), stitcher_.width(), stitcher_.rows());
        statusCol = RGB(74, 222, 128);
    } else if (stitcher_.rows() <= stitcher_.frameHeight()) {
        lstrcpynW(status, autoScroll_ ? tr(StrId::ScrollStatusAuto) : tr(StrId::ScrollStatusManual), ARRAYSIZE(status));
        statusCol = RGB(148, 163, 184);
    } else {
        swprintf_s(status, L"%d × %d%s", stitcher_.width(), stitcher_.rows(), autoScroll_ ? tr(StrId::ScrollStatusAutoSuffix) : L"");
    }
    SetTextColor(mem, statusCol);
    RECT textRc{ px(10.0f), 0, buttonRect(0).left - px(6.0f), barH_ };
    DrawTextW(mem, status, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    const wchar_t* labels[BtCount] = {
        tr(StrId::GlyphScrollAuto), tr(StrId::GlyphOcr), tr(StrId::GlyphPin),
        tr(StrId::GlyphSave), L"✕", L"✓"
    };
    for (int i = 0; i < BtCount; ++i) {
        RECT br = buttonRect(i);
        bool active = (i == BtAuto && autoScroll_) || (i == BtOcr && (readingOcr_ || ocrBusy_));
        if (active || i == downBtn_ || i == hoverBtn_) {
            COLORREF fillCol = active ? RGB(2, 132, 199) : (i == downBtn_ ? RGB(51, 65, 85) : RGB(51, 65, 85));
            HBRUSH hbr = CreateSolidBrush(fillCol);
            FillRect(mem, &br, hbr);
            DeleteObject(hbr);
        }
        COLORREF fg = RGB(241, 245, 249);
        if (i == BtOk) fg = RGB(74, 222, 128);
        else if (i == BtCancel) fg = RGB(248, 113, 113);
        SetTextColor(mem, fg);
        DrawTextW(mem, labels[i], -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }

    SelectObject(mem, oldFont);
    DeleteObject(font);

    BitBlt(dc, 0, 0, barW_, barH_, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void ScrollCaptureSession::drawView(HDC dc) {
    RECT rc{};
    GetClientRect(viewHwnd_, &rc);
    int vh = rectH(rc);
    int shown = std::min(trows_, vh);
    int from = std::max(0, trows_ - shown);
    if (trows_ > shown && stitcher_.width() > 0 && tw_ > 0) {
        int curTop = (stitcher_.pos() * tw_) / stitcher_.width();
        int curBot = ((stitcher_.pos() + stitcher_.frameHeight()) * tw_) / stitcher_.width();
        int curMid = (curTop + curBot) / 2;
        if (curTop <= shown / 3) {
            from = 0; // 正在顶部向上拼接时，紧贴顶部展示最新画面
        } else if (curBot >= trows_ - shown / 3) {
            from = trows_ - shown; // 正在底部向下拼接时，紧贴底部展示最新画面
        } else {
            from = std::clamp(curMid - shown / 2, 0, trows_ - shown);
        }
    }

    if (shown > 0 && tw_ > 0 && !thumb_.empty()) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = tw_;
        bi.bmiHeader.biHeight = -shown;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetDIBitsToDevice(dc, 0, 0, static_cast<DWORD>(tw_), static_cast<DWORD>(shown),
                          0, 0, 0, static_cast<UINT>(shown),
                          thumb_.data() + static_cast<size_t>(from) * tw_, &bi, DIB_RGB_COLORS);
    }

    RECT rest{ 0, shown, rc.right, rc.bottom };
    HBRUSH dark = CreateSolidBrush(RGB(30, 41, 59));
    FillRect(dc, &rest, dark);
    DeleteObject(dark);

    HBRUSH accent = CreateSolidBrush(RGB(56, 189, 248));
    FrameRect(dc, &rc, accent);
    if (!stitcher_.isLost() && shown > 0 && stitcher_.width() > 0) {
        RECT now{
            0,
            (stitcher_.pos() * tw_) / stitcher_.width() - from,
            rc.right,
            ((stitcher_.pos() + stitcher_.frameHeight()) * tw_) / stitcher_.width() - from
        };
        now.top = std::max<LONG>(now.top, 0);
        now.bottom = std::min<LONG>(now.bottom, std::max(shown, 1));
        if (now.bottom > now.top) {
            FrameRect(dc, &now, accent);
            InflateRect(&now, -1, -1);
            if (now.bottom > now.top) FrameRect(dc, &now, accent);
        }
    }
    DeleteObject(accent);
}

void ScrollCaptureSession::triggerOcrOnLong() {
    if (ocrBusy_) return;
    if (readingOcr_) {
        closeOcrResultPanel();
        readingOcr_ = false;
        setHotkeys(true);
        SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }

    int prevRows = stitcher_.rows();
    stitcher_.finish();
    ImageBuffer img = stitcher_.snapshotImage();
    stitcher_.truncateRows(prevRows);
    if (img.empty()) return;

    autoScroll_ = false;
    KillTimer(barHwnd_, kTimerAutoScroll);
    ocrBusy_ = true;
    uint32_t seq = ++ocrSeq_;
    HWND target = barHwnd_;
    float dpi = dpi_;
    InvalidateRect(barHwnd_, nullptr, FALSE);

    std::thread([img = std::move(img), dpi, seq, target]() mutable {
        auto* res = new OcrResult(OcrClient::instance().recognize(img, dpi));
        if (!PostMessageW(target, WM_SCROLL_OCR_DONE, static_cast<WPARAM>(seq), reinterpret_cast<LPARAM>(res))) {
            delete res;
        }
    }).detach();
}

void ScrollCaptureSession::handleButton(int idx) {
    if (idx == BtCancel) {
        cancel();
        return;
    }
    if (idx == BtAuto) {
        autoScroll_ = !autoScroll_;
        autoIdleTicks_ = 0;
        if (autoScroll_) {
            // 点击开启后立即自动把光标移入选区中心并马上起滚，无需用户手动把鼠标挪进去
            hoverBtn_ = downBtn_ = -1;
            POINT center{ (screenRc_.left + screenRc_.right) / 2, (screenRc_.top + screenRc_.bottom) / 2 };
            SetCursorPos(center.x, center.y);
            SetTimer(barHwnd_, kTimerAutoScroll, kAutoScrollMs, nullptr);
            onAutoScrollTick();
        } else {
            KillTimer(barHwnd_, kTimerAutoScroll);
        }
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }
    if (idx == BtOcr) {
        triggerOcrOnLong();
        return;
    }

    if (stitcher_.isFirst() || stitcher_.rows() <= 0) {
        cancel();
        return;
    }

    autoScroll_ = false;
    KillTimer(barHwnd_, kTimerGrab);
    KillTimer(barHwnd_, kTimerAutoScroll);
    if (readingOcr_) {
        closeOcrResultPanel();
        readingOcr_ = false;
    }

    int prevRows = stitcher_.rows();
    stitcher_.finish();
    ImageBuffer img = stitcher_.snapshotImage();

    if (idx == BtSave) {
        for (HWND wnd : { frameHwnd_, viewHwnd_, barHwnd_ }) {
            if (wnd) ShowWindow(wnd, SW_HIDE);
        }
        setHotkeys(false);
        std::wstring savedPath;
        bool picked = pickSaveImagePath(ownerMsgHwnd_, savedPath);
        if (!active_) return;
        if (picked) {
            auto histFn = cb_.onRecordHistory;
            HWND owner = ownerMsgHwnd_;
            std::wstring fmtTpl = tr(StrId::ScrollSavedFmt);
            // 立刻关闭长截图浮窗，PNG 编码写盘与收藏夹写入均由后台 I/O 队列异步完成（零卡顿）
            cancel();

            auto sharedImg = std::make_shared<ImageBuffer>(std::move(img));
            enqueueBackgroundIo([sharedImg, savedPath, owner, fmtTpl]() {
                if (saveImageToFile(savedPath, *sharedImg) && owner) {
                    wchar_t nbuf[512]{};
                    swprintf_s(nbuf, fmtTpl.c_str(), savedPath.c_str());
                    auto* msg = new std::wstring(nbuf);
                    if (!PostMessageW(owner, WM_ASYNC_NOTIFY, 0, reinterpret_cast<LPARAM>(msg))) {
                        delete msg;
                    }
                }
            });
            if (histFn) histFn(*sharedImg, L"长截图");
        } else {
            stitcher_.truncateRows(prevRows);
            for (HWND wnd : { frameHwnd_, viewHwnd_, barHwnd_ }) {
                if (wnd) ShowWindow(wnd, SW_SHOWNOACTIVATE);
            }
            setHotkeys(true);
            quietTicks_ = 0;
            SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
        }
        return;
    }

    if (idx == BtPin) {
        auto pinFn = cb_.onPin;
        auto histFn = cb_.onRecordHistory;
        POINT pt{ screenRc_.left, screenRc_.top };
        cancel();
        if (histFn) histFn(img, L"长截图");
        if (pinFn) pinFn(img, pt);
        return;
    }

    // BtOk：复制到剪贴板 + 写入历史记录
    copyImageToClipboard(ownerMsgHwnd_, img);
    auto histFn = cb_.onRecordHistory;
    auto notifyFn = cb_.onNotify;
    cancel();
    if (histFn) histFn(img, L"长截图");
    if (notifyFn) {
        wchar_t msg[96]{};
        swprintf_s(msg, tr(StrId::ScrollCopiedFmt), img.width, img.height);
        notifyFn(kAppName, msg);
    }
}

LRESULT CALLBACK ScrollCaptureSession::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ScrollCaptureSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<ScrollCaptureSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ScrollCaptureSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    }
    if (self) return self->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT ScrollCaptureSession::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;

    if (hwnd == frameHwnd_) {
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            HBRUSH br = CreateSolidBrush(RGB(56, 189, 248));
            FillRect(dc, &ps.rcPaint, br);
            DeleteObject(br);
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    if (hwnd == viewHwnd_) {
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            drawView(dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    if (hwnd != barHwnd_ || !active_) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        drawBar(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerGrab) onTick();
        else if (wp == kTimerAutoScroll) onAutoScrollTick();
        return 0;

    case WM_HOTKEY:
        handleButton(wp == kHkDone ? BtOk : BtCancel);
        return 0;

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitButton(pt);
        if (hit != hoverBtn_) {
            hoverBtn_ = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        hoverBtn_ = downBtn_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        downBtn_ = hitButton(pt);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitButton(pt);
        int was = downBtn_;
        downBtn_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit >= 0 && hit == was) {
            handleButton(hit);
        }
        return 0;
    }
    case WM_SCROLL_OCR_DONE: {
        auto* res = reinterpret_cast<OcrResult*>(lp);
        if (!res) return 0;
        if (static_cast<uint32_t>(wp) != ocrSeq_) {
            delete res;
            return 0;
        }
        ocrBusy_ = false;
        if (res->ok && !res->lines.empty()) {
            readingOcr_ = true;
            setHotkeys(false);
            RECT anchorRc = screenRc_;
            if (viewHwnd_) anchorRc.right += tw_ + px(8.0f);
            showOcrResultPanel(hInst_, barHwnd_, *res, anchorRc, false, [this]() {
                if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ScrollOcrCopied));
                cancel();
            });
            SetTimer(barHwnd_, kTimerGrab, 250, nullptr);
        } else if (cb_.onNotify) {
            cb_.onNotify(kAppName, res->error.empty() ? tr(StrId::OcrStatusEmpty) : res->error.c_str());
        }
        delete res;
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ==================== CLI 拼接自测 ====================

int runScrollSelfTestCli() {
    // 合成一张 480x1600 的真实感长图（带固定 36px 顶栏 + 固定 32px 底栏 + 中间丰富渐变纹理）
    constexpr int W = 480;
    constexpr int H = 400;
    constexpr int HEADER = 36;
    constexpr int FOOTER = 32;
    constexpr int CONTENT_H = 1200; // 内容区总高度（应拼出 HEADER + CONTENT_H + FOOTER = 1268 行）

    std::vector<uint32_t> content(static_cast<size_t>(W) * CONTENT_H);
    for (int y = 0; y < CONTENT_H; ++y) {
        uint32_t seed = static_cast<uint32_t>(y * 2654435761u + 17u);
        for (int x = 0; x < W; ++x) {
            seed = seed * 1664525u + 1013904223u;
            uint8_t r = static_cast<uint8_t>((seed >> 16) ^ (x * 3 + y));
            uint8_t g = static_cast<uint8_t>((seed >> 8) ^ (y * 5));
            uint8_t b = static_cast<uint8_t>(seed ^ (x * 7));
            content[static_cast<size_t>(y) * W + x] = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
        }
    }

    ScrollStitcher st;
    if (!st.init(W, H)) return 10;

    std::vector<uint32_t> frame(static_cast<size_t>(W) * H);
    const int bodyH = H - HEADER - FOOTER;
    const int maxOff = CONTENT_H - bodyH;
    for (int off = 0; off <= maxOff; off += 110) {
        int curOff = std::min(off, maxOff);
        // 固定顶栏
        for (int y = 0; y < HEADER; ++y)
            for (int x = 0; x < W; ++x)
                frame[static_cast<size_t>(y) * W + x] = 0xFF1E293Bu;
        // 滚动内容区
        std::memcpy(frame.data() + static_cast<size_t>(HEADER) * W,
                    content.data() + static_cast<size_t>(curOff) * W,
                    static_cast<size_t>(bodyH) * W * 4);
        // 固定底栏
        for (int y = H - FOOTER; y < H; ++y)
            for (int x = 0; x < W; ++x)
                frame[static_cast<size_t>(y) * W + x] = 0xFF0F172Au;

        st.feedFrame(frame.data());
        if (curOff == maxOff) break;
    }
    // 再补最后一帧确保到达最底部
    {
        for (int y = 0; y < HEADER; ++y)
            for (int x = 0; x < W; ++x)
                frame[static_cast<size_t>(y) * W + x] = 0xFF1E293Bu;
        std::memcpy(frame.data() + static_cast<size_t>(HEADER) * W,
                    content.data() + static_cast<size_t>(maxOff) * W,
                    static_cast<size_t>(bodyH) * W * 4);
        for (int y = H - FOOTER; y < H; ++y)
            for (int x = 0; x < W; ++x)
                frame[static_cast<size_t>(y) * W + x] = 0xFF0F172Au;
        st.feedFrame(frame.data());
    }
    st.finish();

    const int expectedRows = HEADER + CONTENT_H + FOOTER;
    if (st.rows() != expectedRows) return 20;

    // 校验拼接出的内容区每个像素与原始长图 100% 字节相等（0 像素误差）
    ImageBuffer out = st.snapshotImage();
    const auto* px = reinterpret_cast<const uint32_t*>(out.pixels.data());
    for (int y = 0; y < CONTENT_H; ++y) {
        if (std::memcmp(px + static_cast<size_t>(HEADER + y) * W,
                        content.data() + static_cast<size_t>(y) * W,
                        static_cast<size_t>(W) * 4) != 0) {
            return 30;
        }
    }

    // 用例 2：高难真实聊天窗场景压力测试（固定顶栏 + 白底文字条纹 + 底部 90px 半透明白渐变遮罩 + 底部悬浮红色 ↓ 按钮 + 右侧悬浮橙色 90% 徽章）
    {
        constexpr int W2 = 480;
        constexpr int H2 = 420;
        constexpr int HDR2 = 32;
        constexpr int BODY2_H = 1400;
        const int viewBody = H2 - HDR2;

        // 合成白底、深灰模拟文字段落行（不同行宽/缩进/字符节奏，避免伪周期平局）
        std::vector<uint32_t> doc(static_cast<size_t>(W2) * BODY2_H, 0xFFFFFFFFu);
        for (int y = 0; y < BODY2_H; ++y) {
            int lineIdx = y / 22;
            int inLine = y % 22;
            if (inLine >= 5 && inLine < 17) {
                uint32_t seed = static_cast<uint32_t>(lineIdx * 2654435761u + inLine * 97u + 13u);
                int leftMargin = 28 + static_cast<int>((lineIdx * 17) % 36);
                int rightLimit = W2 - 44 - static_cast<int>((lineIdx * 53) % 140);
                for (int x = leftMargin; x < rightLimit; ++x) {
                    seed = seed * 1664525u + 1013904223u;
                    bool ink = ((seed >> 24) & 3u) != 0 && ((x + lineIdx * 5) % 9 != 0);
                    if (ink) {
                        uint8_t shade = static_cast<uint8_t>(30 + ((seed >> 16) & 0x3F));
                        doc[static_cast<size_t>(y) * W2 + x] =
                            0xFF000000u | (uint32_t(shade) << 16) | (uint32_t(shade) << 8) | shade;
                    }
                }
            }
        }

        ScrollStitcher st2;
        if (!st2.init(W2, H2)) return 40;

        std::vector<uint32_t> f2(static_cast<size_t>(W2) * H2);
        const int maxOff2 = BODY2_H - viewBody;
        for (int off = 0; ; off += 105) {
            int curOff = std::min(off, maxOff2);
            // 固定顶栏
            for (int y = 0; y < HDR2; ++y) {
                for (int x = 0; x < W2; ++x) {
                    f2[static_cast<size_t>(y) * W2 + x] = 0xFF202938u;
                }
            }
            // 正文
            std::memcpy(f2.data() + static_cast<size_t>(HDR2) * W2,
                        doc.data() + static_cast<size_t>(curOff) * W2,
                        static_cast<size_t>(viewBody) * W2 * 4);

            // 叠加底部 90px 半透明白色渐变遮罩（模拟聊天窗口底部的渐隐雾化层）
            constexpr int kFadeH = 90;
            for (int y = H2 - kFadeH; y < H2; ++y) {
                int alpha = ((y - (H2 - kFadeH)) * 210) / kFadeH; // 0 -> 210
                uint32_t* row = f2.data() + static_cast<size_t>(y) * W2;
                for (int x = 0; x < W2; ++x) {
                    uint32_t v = row[x];
                    int b = v & 0xFF, g = (v >> 8) & 0xFF, r = (v >> 16) & 0xFF;
                    b = (b * (255 - alpha) + 255 * alpha) / 255;
                    g = (g * (255 - alpha) + 255 * alpha) / 255;
                    r = (r * (255 - alpha) + 255 * alpha) / 255;
                    row[x] = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | static_cast<uint32_t>(b);
                }
            }

            // 叠加底部悬浮 34x34 亮红色圆形 ↓ 按钮（位置固定在视口底部，不贴底边）
            const int btnCx = W2 / 2;
            const int btnCy = H2 - 41;
            for (int y = btnCy - 17; y <= btnCy + 17; ++y) {
                for (int x = btnCx - 17; x <= btnCx + 17; ++x) {
                    int dx = x - btnCx, dy = y - btnCy;
                    if (dx * dx + dy * dy <= 17 * 17) {
                        f2[static_cast<size_t>(y) * W2 + x] = 0xFFE61E1Eu; // 鲜红，方便精准检测残留
                    }
                }
            }

            // 叠加右侧 32x32 橙色悬浮徽章（模拟 90% 圆标）
            for (int y = 160; y < 192; ++y) {
                for (int x = W2 - 36; x < W2 - 4; ++x) {
                    f2[static_cast<size_t>(y) * W2 + x] = 0xFFF59E0Bu;
                }
            }

            st2.feedFrame(f2.data());
            if (curOff == maxOff2) break;
        }
        st2.finish();

        const int expected2 = HDR2 + BODY2_H;
        if (std::abs(st2.rows() - expected2) > 2) return 50;

        ImageBuffer out2 = st2.snapshotImage();
        const auto* px2 = reinterpret_cast<const uint32_t*>(out2.pixels.data());

        // 验证中间大段正文 [HDR2 + 100, HDR2 + 1100) 内：
        // 1) 红色悬浮 ↓ 按钮重影像素必须 == 0；
        // 2) 非右侧悬浮徽章区域与原始纯净正文差异像素率 < 1%（证明渐变发灰已被深度覆盖彻底洗净）
        int redGhostCount = 0;
        int mismatchCount = 0;
        int checkedCount = 0;
        for (int y = 100; y < 1100; ++y) {
            const uint32_t* outRow = px2 + static_cast<size_t>(HDR2 + y) * W2;
            const uint32_t* refRow = doc.data() + static_cast<size_t>(y) * W2;
            for (int x = 0; x < W2 - 40; ++x) {
                uint32_t v = outRow[x];
                int r = (v >> 16) & 0xFF, g = (v >> 8) & 0xFF, b = v & 0xFF;
                if (r > 190 && g < 60 && b < 60) ++redGhostCount;
                if (v != refRow[x]) ++mismatchCount;
                ++checkedCount;
            }
        }
        if (redGhostCount > 0) return 60;
        if (checkedCount > 0 && mismatchCount * 100 > checkedCount) return 70;
    }

    // 用例 3：快滚超速失配 + 微回滚无缝自动接回测试
    {
        ScrollStitcher st3;
        if (!st3.init(W, H)) return 80;

        auto makeFrame = [&](int curOff) {
            for (int y = 0; y < HEADER; ++y)
                for (int x = 0; x < W; ++x)
                    frame[static_cast<size_t>(y) * W + x] = 0xFF1E293Bu;
            std::memcpy(frame.data() + static_cast<size_t>(HEADER) * W,
                        content.data() + static_cast<size_t>(curOff) * W,
                        static_cast<size_t>(bodyH) * W * 4);
            for (int y = H - FOOTER; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    frame[static_cast<size_t>(y) * W + x] = 0xFF0F172Au;
        };

        // 1) 正常滚动到 off=330
        for (int off : { 0, 110, 220, 330 }) {
            makeFrame(off);
            st3.feedFrame(frame.data());
        }
        // 2) 模拟猛甩滚轮直接跳到 1.6 屏之外（完全无重叠），连喂 14 帧触发失配提示
        for (int k = 0; k < 14; ++k) {
            makeFrame(std::min(maxOff, 760 + k * 4));
            st3.feedFrame(frame.data());
        }
        if (!st3.isLost()) return 81;

        // 3) 模拟用户稍微回滚回到重叠区 off=440，并继续滚动到底部（验证失配未污染基准，瞬时无缝恢复）
        for (int off : { 440, 560, 680, 790, maxOff }) {
            makeFrame(off);
            st3.feedFrame(frame.data());
        }
        if (st3.isLost()) return 82;
        st3.finish();
        if (st3.rows() != expectedRows) return 83;

        ImageBuffer out3 = st3.snapshotImage();
        const auto* px3 = reinterpret_cast<const uint32_t*>(out3.pixels.data());
        for (int y = 0; y < CONTENT_H; ++y) {
            if (std::memcmp(px3 + static_cast<size_t>(HEADER + y) * W,
                            content.data() + static_cast<size_t>(y) * W,
                            static_cast<size_t>(W) * 4) != 0) {
                return 84;
            }
        }
    }

    // 用例 4：纯向上滚动拼接测试（从最底部一路往上滚到最顶部，含固定顶栏 + 固定底栏，要求 0 像素误差）
    {
        ScrollStitcher st4;
        if (!st4.init(W, H)) return 90;

        auto makeFrame4 = [&](int curOff) {
            for (int y = 0; y < HEADER; ++y)
                for (int x = 0; x < W; ++x)
                    frame[static_cast<size_t>(y) * W + x] = 0xFF1E293Bu;
            std::memcpy(frame.data() + static_cast<size_t>(HEADER) * W,
                        content.data() + static_cast<size_t>(curOff) * W,
                        static_cast<size_t>(bodyH) * W * 4);
            for (int y = H - FOOTER; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    frame[static_cast<size_t>(y) * W + x] = 0xFF0F172Au;
        };

        for (int off = maxOff; ; off -= 108) {
            int curOff = std::max(0, off);
            makeFrame4(curOff);
            st4.feedFrame(frame.data());
            if (curOff == 0) break;
        }
        st4.finish();
        if (st4.rows() != expectedRows) return 91;

        ImageBuffer out4 = st4.snapshotImage();
        const auto* px4 = reinterpret_cast<const uint32_t*>(out4.pixels.data());
        for (int y = 0; y < CONTENT_H; ++y) {
            if (std::memcmp(px4 + static_cast<size_t>(HEADER + y) * W,
                            content.data() + static_cast<size_t>(y) * W,
                            static_cast<size_t>(W) * 4) != 0) {
                return 92;
            }
        }
    }

    // 用例 5：从页面中间起步 -> 先向下滚到底 -> 再一路向上滚到顶（双向混合拼接，要求 0 像素误差且底栏完整）
    {
        ScrollStitcher st5;
        if (!st5.init(W, H)) return 95;

        auto makeFrame5 = [&](int curOff) {
            for (int y = 0; y < HEADER; ++y)
                for (int x = 0; x < W; ++x)
                    frame[static_cast<size_t>(y) * W + x] = 0xFF1E293Bu;
            std::memcpy(frame.data() + static_cast<size_t>(HEADER) * W,
                        content.data() + static_cast<size_t>(curOff) * W,
                        static_cast<size_t>(bodyH) * W * 4);
            for (int y = H - FOOTER; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    frame[static_cast<size_t>(y) * W + x] = 0xFF0F172Au;
        };

        const int midOff = maxOff / 2;
        for (int off = midOff; ; off += 105) {
            int curOff = std::min(maxOff, off);
            makeFrame5(curOff);
            st5.feedFrame(frame.data());
            if (curOff == maxOff) break;
        }
        for (int off = maxOff - 105; ; off -= 105) {
            int curOff = std::max(0, off);
            makeFrame5(curOff);
            st5.feedFrame(frame.data());
            if (curOff == 0) break;
        }
        st5.finish();
        if (st5.rows() != expectedRows) return 96;

        ImageBuffer out5 = st5.snapshotImage();
        const auto* px5 = reinterpret_cast<const uint32_t*>(out5.pixels.data());
        for (int y = 0; y < CONTENT_H; ++y) {
            if (std::memcmp(px5 + static_cast<size_t>(HEADER + y) * W,
                            content.data() + static_cast<size_t>(y) * W,
                            static_cast<size_t>(W) * 4) != 0) {
                return 97;
            }
        }
    }

    // 用例 6：复现桌面输入法悬浮栏压在视口中下部时“一路向上滚动 + 停稳刷新”，验证 0 叠影残留
    {
        constexpr int W6 = 480;
        constexpr int H6 = 420;
        constexpr int HDR6 = 32;
        constexpr int BODY6_H = 1400;
        const int viewBody6 = H6 - HDR6;

        std::vector<uint32_t> doc6(static_cast<size_t>(W6) * BODY6_H, 0xFFFFFFFFu);
        for (int y = 0; y < BODY6_H; ++y) {
            int lineIdx = y / 22;
            int inLine = y % 22;
            if (inLine >= 5 && inLine < 17) {
                uint32_t seed = static_cast<uint32_t>(lineIdx * 2654435761u + inLine * 131u + 29u);
                int leftMargin = 24 + static_cast<int>((lineIdx * 19) % 40);
                int rightLimit = W6 - 24 - static_cast<int>((lineIdx * 47) % 110);
                for (int x = leftMargin; x < rightLimit; ++x) {
                    seed = seed * 1664525u + 1013904223u;
                    bool ink = ((seed >> 24) & 3u) != 0 && ((x + lineIdx * 7) % 10 != 0);
                    if (ink) {
                        uint8_t shade = static_cast<uint8_t>(28 + ((seed >> 16) & 0x3F));
                        doc6[static_cast<size_t>(y) * W6 + x] =
                            0xFF000000u | (uint32_t(shade) << 16) | (uint32_t(shade) << 8) | shade;
                    }
                }
            }
        }

        ScrollStitcher st6;
        if (!st6.init(W6, H6)) return 100;

        std::vector<uint32_t> f6(static_cast<size_t>(W6) * H6);
        const int maxOff6 = BODY6_H - viewBody6;
        auto makeFrame6 = [&](int curOff) {
            for (int y = 0; y < HDR6; ++y)
                for (int x = 0; x < W6; ++x)
                    f6[static_cast<size_t>(y) * W6 + x] = 0xFF1E293Bu;
            std::memcpy(f6.data() + static_cast<size_t>(HDR6) * W6,
                        doc6.data() + static_cast<size_t>(curOff) * W6,
                        static_cast<size_t>(viewBody6) * W6 * 4);
            // 叠加模拟桌面搜狗输入法蓝色悬浮条（固定在视口中下部 y ∈ [220, 260], x ∈ [210, 456]）
            for (int y = 220; y < 260; ++y) {
                for (int x = 210; x < 456; ++x) {
                    bool border = (y < 223 || y >= 257 || x < 213 || x >= 453 || (x % 24 < 6 && y >= 230 && y < 250));
                    f6[static_cast<size_t>(y) * W6 + x] = border ? 0xFF1D8CF8u : 0xFFF0F9FFu;
                }
            }
        };

        for (int off = maxOff6; ; off -= 64) {
            int curOff = std::max(0, off);
            makeFrame6(curOff);
            st6.feedFrame(f6.data());
            if (curOff == 0) break;
        }
        // 模拟滚到顶停稳触发 refreshTail
        makeFrame6(0);
        st6.refreshTail(f6.data());
        st6.finish();

        const int expected6 = HDR6 + BODY6_H;
        if (std::abs(st6.rows() - expected6) > 2) return 101;

        ImageBuffer out6 = st6.snapshotImage();
        const auto* px6 = reinterpret_cast<const uint32_t*>(out6.pixels.data());
        // 检查滚过悬浮条区域的大段正文 [260, 1180)：亮蓝输入法条重影像素必须 == 0
        int blueGhostCount = 0;
        int mismatch6 = 0;
        int checked6 = 0;
        for (int y = 260; y < 1180; ++y) {
            const uint32_t* outRow = px6 + static_cast<size_t>(HDR6 + y) * W6;
            const uint32_t* refRow = doc6.data() + static_cast<size_t>(y) * W6;
            for (int x = 0; x < W6; ++x) {
                uint32_t v = outRow[x];
                int r = (v >> 16) & 0xFF, b = v & 0xFF;
                if (b > 200 && r < 80) ++blueGhostCount;
                if (v != refRow[x]) ++mismatch6;
                ++checked6;
            }
        }
        if (blueGhostCount > 0) return 102;
        if (checked6 > 0 && mismatch6 * 100 > checked6) return 103;
    }

    return 0;
}

} // namespace yg
