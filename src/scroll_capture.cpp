#include "scroll_capture.h"
#include "capture.h"
#include "dxgi_capture.h"
#include "lang.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include <algorithm>
#include <cstring>
#include <thread>
#include <unordered_map>

namespace yg {

namespace {

constexpr wchar_t kScrollClass[] = L"YGShot_ScrollAuxWindow";
constexpr UINT_PTR kTimerGrab = 1;
constexpr UINT_PTR kTimerAutoScroll = 2;
constexpr UINT kTickActiveMs = 16;   // 60FPS 高速采样，同手速下单帧滚动位移减半
constexpr UINT kTickQuietMs  = 45;   // 静默期仅温和降频到 45ms，彻底消灭 120ms 起步盲区
constexpr int  kQuietSlowAfter = 120; // 连续静止 ~2 秒后再降频
constexpr int  kTailRefreshTick = 6;  // 停稳 ~100ms 后刷新尾部清晰帧
constexpr UINT kAutoScrollMs = 24;   // 高频微步自动滚动节拍（配合帧采样背压流控，绝不滚穿重叠区）
constexpr int  kAutoWheelMicro = 24; // 单微步滚轮增量（5 步 = 1 标准刻度 120，兼容 IDE 按行累计缓冲）
constexpr int  kAutoStationaryMinDelta = 360; // 双重触底确认：至少累计 3 个完整刻度
constexpr ULONGLONG kAutoStationaryMinMs = 450; // 且持续 450ms 画布无新内容才自动停止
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
    int c0 = 0, c1 = cols;
    activeColRange(w, cols, colStepX, c0, c1);
    const int activeCols = std::max(1, c1 - c0);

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

    // 计算横向 8 条带 6-bit 量化行哈希（bandHash）与全行稀疏重定位哈希（rowHash）
    constexpr uint64_t kFnvOffset = 1469598103934665603ULL;
    constexpr uint64_t kFnvPrime  = 1099511628211ULL;
    bandHash.assign(static_cast<size_t>(h) * static_cast<size_t>(kBands), 0);
    rowHash.assign(static_cast<size_t>(h), 0);

    for (int y = 0; y < h; ++y) {
        const uint8_t* lRow = lum.data() + static_cast<size_t>(y) * cols;
        const uint8_t* fRow = feat.data() + static_cast<size_t>(y) * cols;
        uint64_t* bOut = bandHash.data() + static_cast<size_t>(y) * kBands;

        uint64_t fullH = kFnvOffset;
        int fullTextured = 0;
        for (int c = c0; c < c1; ++c) {
            uint8_t q = static_cast<uint8_t>(lRow[c] >> 2);
            fullH = (fullH ^ q) * kFnvPrime;
            if (fRow[c]) ++fullTextured;
        }
        rowHash[static_cast<size_t>(y)] = (fullTextured >= 3) ? (fullH ? fullH : 1ULL) : 0ULL;

        for (int b = 0; b < kBands; ++b) {
            int bc0 = c0 + (b * activeCols) / kBands;
            int bc1 = c0 + ((b + 1) * activeCols) / kBands;
            if (bc1 <= bc0) continue;
            uint64_t bh = kFnvOffset;
            int minV = 255, maxV = 0;
            int bFeat = 0;
            for (int c = bc0; c < bc1; ++c) {
                int v = lRow[c];
                if (v < minV) minV = v;
                if (v > maxV) maxV = v;
                if (fRow[c]) ++bFeat;
                bh = (bh ^ static_cast<uint8_t>(v >> 2)) * kFnvPrime;
            }
            if (maxV - minV >= 12 || bFeat >= 2) {
                bOut[b] = bh ? bh : 1ULL;
            }
        }
    }

    // 计算顶部/底部连续纯色空白行数与整帧纯空白判定（供跨空白桥接使用）
    auto rowIsUniformAs = [&](int y, int refLum) -> bool {
        const uint8_t* lRow = lum.data() + static_cast<size_t>(y) * cols;
        for (int c = c0; c < c1; ++c) {
            if (std::abs(static_cast<int>(lRow[c]) - refLum) > 4) return false;
        }
        return true;
    };
    blankLumTop = lum[static_cast<size_t>(c0)];
    blankLumBot = lum[static_cast<size_t>(h - 1) * cols + c0];
    blankTopRun = 0;
    while (blankTopRun < h && rowIsUniformAs(blankTopRun, blankLumTop)) ++blankTopRun;
    blankBottomRun = 0;
    while (blankBottomRun < h && rowIsUniformAs(h - 1 - blankBottomRun, blankLumBot)) ++blankBottomRun;
    isBlank = (blankTopRun == h);
    if (isBlank) {
        const int midX = sampleX((c0 + c1) / 2);
        const uint8_t* p = bgra + (static_cast<size_t>(h / 2) * w + midX) * 4;
        blankColorBgra = 0xFF000000u | (uint32_t(p[2]) << 16) | (uint32_t(p[1]) << 8) | uint32_t(p[0]);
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

// 固定顶/底栏分割线精细回退（借鉴 SnapCut RefineFixedEdge）：
// 当固定栏内侧紧贴大片与正文同底色的空白留白时，向边缘方向寻找横跨 >=75% 有效列的真实分割线/背景跳变，
// 精准收敛固定栏边界，绝不误吞正文顶部/底部的留白间距。
int ScrollStitcher::refineFixedEdge(const FrameProfile& cur, int run, bool fromBottom, int c0, int c1) {
    if (run < 8 || run >= cur.h - 12) return run;
    const int activeCols = std::max(1, c1 - c0);
    const int yStart = fromBottom ? (cur.h - run) : 0;
    const int yEnd   = fromBottom ? cur.h : run;
    int texturedRows = 0;
    for (int y = yStart; y < yEnd; ++y) {
        if (cur.rowHasFeat[static_cast<size_t>(y)]) ++texturedRows;
    }
    // 仅有纯色静态空白（无任何标题文字/图标/边框纹理）绝不判作固定栏
    if (texturedRows < 2) {
        // 例外：纯色深色/彩色顶底栏（已在 edgeIsBar 通过亮度跳变校验）保留原 run
        int edgeY = fromBottom ? (cur.h - run) : (run - 1);
        int adjY  = fromBottom ? std::max(0, edgeY - 1) : std::min(cur.h - 1, edgeY + 1);
        const uint8_t* r1 = cur.lum.data() + static_cast<size_t>(edgeY) * cur.cols;
        const uint8_t* r2 = cur.lum.data() + static_cast<size_t>(adjY) * cur.cols;
        int jumpCnt = 0;
        for (int c = c0; c < c1; ++c) {
            if (std::abs(static_cast<int>(r1[c]) - static_cast<int>(r2[c])) >= 12) ++jumpCnt;
        }
        return (jumpCnt * 4 >= activeCols * 3) ? run : 0;
    }

    for (int dist = run; dist >= 8; --dist) {
        int y = fromBottom ? (cur.h - dist) : dist;
        if (y <= 0 || y >= cur.h) continue;
        const uint8_t* rPrev = cur.lum.data() + static_cast<size_t>(y - 1) * cur.cols;
        const uint8_t* rCur  = cur.lum.data() + static_cast<size_t>(y) * cur.cols;
        int jumpCnt = 0;
        for (int c = c0; c < c1; ++c) {
            if (std::abs(static_cast<int>(rPrev[c]) - static_cast<int>(rCur[c])) >= 4) ++jumpCnt;
        }
        if (jumpCnt * 4 >= activeCols * 3) return dist;
    }
    return run;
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
        canvasRowHash_.reserve(static_cast<size_t>(h_) * 6);
        canvasStatic_.reserve(static_cast<size_t>(h_) * 6 * static_cast<size_t>(maskCols_));
        frameStatic_.assign(static_cast<size_t>(h_) * static_cast<size_t>(maskCols_), 0);
        staticRaw_.assign(static_cast<size_t>(h_) * static_cast<size_t>(maskCols_), 0);
        prevPixels_.resize(static_cast<size_t>(h_) * rowBytes_);
        initFramePixels_.resize(static_cast<size_t>(h_) * rowBytes_);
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
    canvasRowHash_.clear(); canvasRowHash_.shrink_to_fit();
    canvasStatic_.clear(); canvasStatic_.shrink_to_fit();
    frameStatic_.clear();  frameStatic_.shrink_to_fit();
    staticRaw_.clear();    staticRaw_.shrink_to_fit();
    canvasH_ = 0;
    pos_ = 0;
    predicted_ = 0;
    dirtyFromRow_ = 0;
    inBlankBridge_ = false;
    blankBridgeTravel_ = 0;
    blankBridgeColor_ = 0xFFFFFFFFu;
    prev_ = {};
    prevPixels_.clear(); prevPixels_.shrink_to_fit();
    initFramePixels_.clear(); initFramePixels_.shrink_to_fit();
    badScratch_.clear();
    fixedTop_ = fixedBottom_ = 0;
    candTop_ = candBottom_ = 0;
    topHits_ = bottomHits_ = topMiss_ = bottomMiss_ = 0;
    fixedLeft_ = fixedRight_ = 0;
    candLeft_ = candRight_ = 0;
    leftHits_ = rightHits_ = leftMiss_ = rightMiss_ = 0;
    leftFillColor_ = rightFillColor_ = 0xFFFFFFFFu;
    leftEdgeColor_ = rightEdgeColor_ = 0;
    lastShift_ = 0;
    haveShift_ = false;
    lostMotion_ = 0;
}

void ScrollStitcher::effectiveColRange(int cols, int colStepX, int& c0, int& c1) const {
    activeColRange(w_, cols, colStepX, c0, c1);
    const int step = std::max(1, colStepX);
    int nc0 = c0;
    int nc1 = c1;
    if (fixedLeft_ > 0) {
        nc0 = std::max(nc0, (fixedLeft_ + step - 1) / step);
    }
    if (fixedRight_ > 0) {
        nc1 = std::min(nc1, (w_ - fixedRight_) / step);
    }
    if (nc1 - nc0 >= 8) {
        c0 = nc0;
        c1 = nc1;
    }
}

void ScrollStitcher::sampleSideFillStyle(int x0, int x1, bool edgeOnRight,
                                         uint32_t& outFill, uint32_t& outEdge) const {
    outFill = 0xFFFFFFFFu;
    outEdge = 0;
    if (initFramePixels_.empty() || x1 <= x0 || h_ <= 0) return;
    x0 = std::clamp(x0, 0, w_);
    x1 = std::clamp(x1, x0, w_);
    if (x1 <= x0) return;

    const int cTop = contentTop();
    const int cBot = contentBottom();
    const int yStart = std::clamp(cTop, 0, h_ - 1);
    const int yEnd = std::clamp(cBot, yStart + 1, h_);
    // 避开最边缘 2px 分割线采样内部像素，5-bit RGB 直方图取最高频众数色作为主背景色
    const int sx0 = std::min(x1 - 1, x0 + (edgeOnRight ? 0 : std::min(3, (x1 - x0) / 4)));
    const int sx1 = std::max(sx0 + 1, x1 - (edgeOnRight ? std::min(3, (x1 - x0) / 4) : 0));

    struct Bucket {
        uint32_t count = 0;
        uint64_t sumB = 0, sumG = 0, sumR = 0;
    };
    std::unordered_map<uint16_t, Bucket> hist;
    const int yStep = std::max(1, (yEnd - yStart) / 96);
    const int xStep = std::max(1, (sx1 - sx0) / 64);
    for (int y = yStart; y < yEnd; y += yStep) {
        const uint8_t* row = initFramePixels_.data() + static_cast<size_t>(y) * rowBytes_;
        for (int x = sx0; x < sx1; x += xStep) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            uint16_t key = static_cast<uint16_t>(((p[2] >> 3) << 10) | ((p[1] >> 3) << 5) | (p[0] >> 3));
            auto& b = hist[key];
            ++b.count;
            b.sumB += p[0];
            b.sumG += p[1];
            b.sumR += p[2];
        }
    }
    uint32_t bestCnt = 0;
    Bucket bestB{};
    for (const auto& kv : hist) {
        if (kv.second.count > bestCnt) {
            bestCnt = kv.second.count;
            bestB = kv.second;
        }
    }
    if (bestCnt > 0) {
        uint8_t b = static_cast<uint8_t>(bestB.sumB / bestCnt);
        uint8_t g = static_cast<uint8_t>(bestB.sumG / bestCnt);
        uint8_t r = static_cast<uint8_t>(bestB.sumR / bestCnt);
        outFill = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
    }

    // 探测侧栏贴近滚动区边缘的 1px 竖向分割线：若 >=60% 行颜色一致且明显区别于底色，一并向下优雅延展
    const int edgeX = edgeOnRight ? (x1 - 1) : x0;
    if (edgeX >= 0 && edgeX < w_) {
        const int fb = static_cast<int>(outFill & 0xFFu);
        const int fg = static_cast<int>((outFill >> 8) & 0xFFu);
        const int fr = static_cast<int>((outFill >> 16) & 0xFFu);
        int totalRows = 0;
        int diffRows = 0;
        uint64_t sumB = 0, sumG = 0, sumR = 0;
        for (int y = yStart; y < yEnd; y += yStep) {
            const uint8_t* p = initFramePixels_.data() + static_cast<size_t>(y) * rowBytes_ + static_cast<size_t>(edgeX) * 4;
            int d = std::max({ std::abs(int(p[0]) - fb), std::abs(int(p[1]) - fg), std::abs(int(p[2]) - fr) });
            ++totalRows;
            if (d >= 6) {
                ++diffRows;
                sumB += p[0];
                sumG += p[1];
                sumR += p[2];
            }
        }
        if (totalRows > 0 && diffRows * 100 >= totalRows * 60) {
            uint8_t eb = static_cast<uint8_t>(sumB / static_cast<uint64_t>(diffRows));
            uint8_t eg = static_cast<uint8_t>(sumG / static_cast<uint64_t>(diffRows));
            uint8_t er = static_cast<uint8_t>(sumR / static_cast<uint64_t>(diffRows));
            outEdge = 0xFF000000u | (uint32_t(er) << 16) | (uint32_t(eg) << 8) | uint32_t(eb);
        }
    }
}

void ScrollStitcher::fillStaticSideRow(int dy) {
    if ((fixedLeft_ <= 0 && fixedRight_ <= 0) || dy < 0 || dy >= canvasH_) return;
    uint8_t* dstBytes = canvas_.data() + static_cast<size_t>(dy) * rowBytes_;
    auto* dstPx = reinterpret_cast<uint32_t*>(dstBytes);

    if (dy < h_ && !initFramePixels_.empty()) {
        const uint8_t* srcBytes = initFramePixels_.data() + static_cast<size_t>(dy) * rowBytes_;
        if (fixedLeft_ > 0) {
            std::memcpy(dstBytes, srcBytes, static_cast<size_t>(fixedLeft_) * 4);
        }
        if (fixedRight_ > 0) {
            const int rx = w_ - fixedRight_;
            std::memcpy(dstBytes + static_cast<size_t>(rx) * 4,
                        srcBytes + static_cast<size_t>(rx) * 4,
                        static_cast<size_t>(fixedRight_) * 4);
        }
        return;
    }

    if (fixedLeft_ > 0) {
        std::fill(dstPx, dstPx + fixedLeft_, leftFillColor_);
        if (leftEdgeColor_ != 0) {
            dstPx[fixedLeft_ - 1] = leftEdgeColor_;
        }
    }
    if (fixedRight_ > 0) {
        const int rx = w_ - fixedRight_;
        std::fill(dstPx + rx, dstPx + w_, rightFillColor_);
        if (rightEdgeColor_ != 0) {
            dstPx[rx] = rightEdgeColor_;
        }
    }
}

void ScrollStitcher::sanitizeCanvasSideBars() {
    if (fixedLeft_ <= 0 && fixedRight_ <= 0) return;
    for (int y = 0; y < canvasH_; ++y) {
        fillStaticSideRow(y);
    }
    dirtyFromRow_ = 0;
}

void ScrollStitcher::detectStaticSideBars(const uint8_t* frame, int shift) {
    if (!frame || prevPixels_.empty() || std::abs(shift) < 6 || w_ < 160) return;
    const int cTop = contentTop();
    const int cBot = contentBottom();
    const int activeH = cBot - cTop;
    if (activeH < 48) return;

    const int bins = w_ / 2;
    if (bins < 40) return;
    const int yStep = std::max(1, activeH / 100);
    const int sampleRows = (activeH + yStep - 1) / yStep;
    const int maxDiffRows = std::max(1, sampleRows / 35);

    std::vector<uint8_t> colStatic(static_cast<size_t>(bins), 0);
    std::vector<uint8_t> colTextured(static_cast<size_t>(bins), 0);
    std::vector<uint8_t> colAvgLum(static_cast<size_t>(bins), 0);
    int movingBins = 0;

    for (int b = 0; b < bins; ++b) {
        const int x = b * 2;
        int diffRows = 0;
        int minL = 255, maxL = 0;
        int gradRows = 0;
        int lumSum = 0;
        int prevL = -1;
        int rows = 0;
        for (int y = cTop; y < cBot; y += yStep) {
            const uint8_t* cp = frame + static_cast<size_t>(y) * rowBytes_ + static_cast<size_t>(x) * 4;
            const uint8_t* pp = prevPixels_.data() + static_cast<size_t>(y) * rowBytes_ + static_cast<size_t>(x) * 4;
            int d = std::max({ std::abs(int(cp[0]) - int(pp[0])),
                               std::abs(int(cp[1]) - int(pp[1])),
                               std::abs(int(cp[2]) - int(pp[2])) });
            if (d > 8) ++diffRows;
            int l = bgraLuma(cp);
            if (l < minL) minL = l;
            if (l > maxL) maxL = l;
            if (prevL >= 0 && std::abs(l - prevL) > 10) ++gradRows;
            prevL = l;
            lumSum += l;
            ++rows;
        }
        colAvgLum[static_cast<size_t>(b)] = (rows > 0) ? static_cast<uint8_t>(lumSum / rows) : 0;
        if (diffRows <= maxDiffRows) {
            colStatic[static_cast<size_t>(b)] = 1;
        } else {
            ++movingBins;
        }
        if (maxL - minL >= 16 || gradRows >= 2) {
            colTextured[static_cast<size_t>(b)] = 1;
        }
    }

    // 至少要有一定宽度的真实滚动列，防止全帧几乎不动时误触发
    if (movingBins < std::max(10, bins / 8)) return;

    // 检查已锁定的侧栏本身是否开始滚动（若连续 3 帧大面积变动则自动解除锁定）
    if (fixedLeft_ > 0) {
        int limB = std::min(bins, fixedLeft_ / 2);
        int movedInSide = 0;
        for (int b = 0; b < limB; ++b) {
            if (!colStatic[static_cast<size_t>(b)]) ++movedInSide;
        }
        if (limB > 0 && movedInSide * 4 >= limB) {
            if (++leftMiss_ >= 3) {
                fixedLeft_ = candLeft_ = leftHits_ = leftMiss_ = 0;
                leftEdgeColor_ = 0;
            }
        } else {
            leftMiss_ = 0;
        }
    }
    if (fixedRight_ > 0) {
        int startB = std::max(0, bins - fixedRight_ / 2);
        int spanB = bins - startB;
        int movedInSide = 0;
        for (int b = startB; b < bins; ++b) {
            if (!colStatic[static_cast<size_t>(b)]) ++movedInSide;
        }
        if (spanB > 0 && movedInSide * 4 >= spanB) {
            if (++rightMiss_ >= 3) {
                fixedRight_ = candRight_ = rightHits_ = rightMiss_ = 0;
                rightEdgeColor_ = 0;
            }
        } else {
            rightMiss_ = 0;
        }
    }

    // 计算滚动区平均亮度（供识别纯色深色/彩色侧栏）
    int moveLumSum = 0;
    for (int b = 0; b < bins; ++b) {
        if (!colStatic[static_cast<size_t>(b)]) moveLumSum += colAvgLum[static_cast<size_t>(b)];
    }
    const int scrollAvgLum = moveLumSum / std::max(1, movingBins);

    auto findVerticalSeparator = [&](int searchLo, int searchHi, bool scanRightToLeft) -> int {
        searchLo = std::clamp(searchLo, 2, w_ - 3);
        searchHi = std::clamp(searchHi, searchLo, w_ - 3);
        auto colHasJump = [&](int x) -> bool {
            int jumpRows = 0, total = 0;
            for (int y = cTop; y < cBot; y += yStep) {
                const uint8_t* pCur = frame + static_cast<size_t>(y) * rowBytes_ + static_cast<size_t>(x) * 4;
                const uint8_t* pAdj = frame + static_cast<size_t>(y) * rowBytes_ + static_cast<size_t>(scanRightToLeft ? (x + 1) : (x - 1)) * 4;
                int d = std::max({ std::abs(int(pCur[0]) - int(pAdj[0])),
                                   std::abs(int(pCur[1]) - int(pAdj[1])),
                                   std::abs(int(pCur[2]) - int(pAdj[2])) });
                ++total;
                if (d >= 6) ++jumpRows;
            }
            return total > 0 && jumpRows * 100 >= total * 60;
        };
        if (scanRightToLeft) {
            for (int x = searchHi; x >= searchLo; --x) {
                if (colHasJump(x)) return x;
            }
        } else {
            for (int x = searchLo; x <= searchHi; ++x) {
                if (colHasJump(x)) return x;
            }
        }
        return -1;
    };

    const int minSidePx = std::max(40, w_ / 12);
    const int maxSidePx = (w_ * 65) / 100;

    // 1) 左侧静止侧栏检测（从最左向右扫描连续静止列）
    if (fixedLeft_ == 0) {
        int runBins = 0;
        const int maxBins = maxSidePx / 2;
        while (runBins < maxBins && colStatic[static_cast<size_t>(runBins)]) ++runBins;
        const int rawLeft = runBins * 2;
        if (rawLeft >= minSidePx) {
            int texBins = 0;
            int lastTexBin = -1;
            int sideLumSum = 0;
            for (int b = 0; b < runBins; ++b) {
                sideLumSum += colAvgLum[static_cast<size_t>(b)];
                if (colTextured[static_cast<size_t>(b)]) {
                    ++texBins;
                    lastTexBin = b;
                }
            }
            const int sideAvgLum = sideLumSum / std::max(1, runBins);
            // 必须含真实前景纹理（如聊天气泡/文字/图标）或明显异于滚动区底色（如深色侧边导航栏），绝不误伤纯白页边距
            if (texBins >= 3 || std::abs(sideAvgLum - scrollAvgLum) >= 18) {
                int refined = rawLeft;
                const int loSearch = std::max(minSidePx / 2, (lastTexBin >= 0) ? (lastTexBin * 2) : (minSidePx / 2));
                int sepX = findVerticalSeparator(loSearch, std::min(w_ - 3, rawLeft), true);
                if (sepX >= minSidePx / 2) {
                    refined = sepX + 1;
                } else if (lastTexBin >= 0 && std::abs(sideAvgLum - scrollAvgLum) < 18) {
                    int contentEnd = (lastTexBin + 1) * 2;
                    refined = std::min(rawLeft, contentEnd + std::min(16, std::max(0, rawLeft - contentEnd) / 2));
                }
                if (refined >= std::max(36, w_ / 14) && refined <= maxSidePx &&
                    (w_ - refined - fixedRight_) >= std::max(80, w_ / 3)) {
                    if (candLeft_ > 0 && std::abs(refined - candLeft_) <= 20) {
                        ++leftHits_;
                        candLeft_ = std::min(candLeft_, refined);
                    } else {
                        candLeft_ = refined;
                        leftHits_ = 1;
                    }
                    if (leftHits_ >= 2) {
                        fixedLeft_ = candLeft_;
                        sampleSideFillStyle(0, fixedLeft_, true, leftFillColor_, leftEdgeColor_);
                        sanitizeCanvasSideBars();
                    }
                }
            }
        } else {
            candLeft_ = leftHits_ = 0;
        }
    }

    // 2) 右侧静止侧栏检测（从最右向左扫描连续静止列）
    if (fixedRight_ == 0) {
        int runBins = 0;
        const int maxBins = maxSidePx / 2;
        while (runBins < maxBins && colStatic[static_cast<size_t>(bins - 1 - runBins)]) ++runBins;
        const int rawRight = runBins * 2;
        if (rawRight >= minSidePx) {
            int texBins = 0;
            int firstTexBin = bins;
            int sideLumSum = 0;
            for (int b = bins - runBins; b < bins; ++b) {
                sideLumSum += colAvgLum[static_cast<size_t>(b)];
                if (colTextured[static_cast<size_t>(b)]) {
                    ++texBins;
                    if (b < firstTexBin) firstTexBin = b;
                }
            }
            const int sideAvgLum = sideLumSum / std::max(1, runBins);
            if (texBins >= 3 || std::abs(sideAvgLum - scrollAvgLum) >= 18) {
                int refined = rawRight;
                const int rawLeftX = w_ - rawRight;
                const int hiSearch = std::min(w_ - minSidePx / 2, (firstTexBin < bins) ? (firstTexBin * 2) : (w_ - minSidePx / 2));
                int sepX = findVerticalSeparator(std::max(2, rawLeftX), hiSearch, false);
                if (sepX >= 2 && (w_ - sepX) >= minSidePx / 2) {
                    refined = w_ - sepX;
                } else if (firstTexBin < bins && std::abs(sideAvgLum - scrollAvgLum) < 18) {
                    int contentLeftX = firstTexBin * 2;
                    int slack = std::max(0, contentLeftX - rawLeftX);
                    refined = std::min(rawRight, w_ - (contentLeftX - std::min(16, slack / 2)));
                }
                if (refined >= std::max(36, w_ / 14) && refined <= maxSidePx &&
                    (w_ - fixedLeft_ - refined) >= std::max(80, w_ / 3)) {
                    if (candRight_ > 0 && std::abs(refined - candRight_) <= 20) {
                        ++rightHits_;
                        candRight_ = std::min(candRight_, refined);
                    } else {
                        candRight_ = refined;
                        rightHits_ = 1;
                    }
                    if (rightHits_ >= 2) {
                        fixedRight_ = candRight_;
                        sampleSideFillStyle(w_ - fixedRight_, w_, false, rightFillColor_, rightEdgeColor_);
                        sanitizeCanvasSideBars();
                    }
                }
            }
        } else {
            candRight_ = rightHits_ = 0;
        }
    }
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
    if (static_cast<int>(cur.rowHash.size()) >= srcStart + rows &&
        static_cast<int>(canvasRowHash_.size()) >= dstStart + rows) {
        std::memcpy(canvasRowHash_.data() + static_cast<size_t>(dstStart),
                    cur.rowHash.data() + static_cast<size_t>(srcStart),
                    static_cast<size_t>(rows) * sizeof(uint64_t));
    }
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

        const int ax0 = activePixelX0();
        const int ax1 = activePixelX1();
        for (int bx = 0; bx < maskCols_; ++bx) {
            const int x0 = bx * 8;
            const int x1 = std::min(w_, x0 + 8);
            if (x1 <= ax0 || x0 >= ax1) continue;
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
        const int ax0 = activePixelX0();
        const int ax1 = activePixelX1();
        for (int bx = 0; bx < maskCols_; ++bx) {
            if (cMask[bx] && !fMask[bx]) {
                const int x0 = std::max(ax0, bx * 8);
                const int x1 = std::min(ax1, bx * 8 + 8);
                if (x1 > x0) {
                    std::memcpy(canvas_.data() + static_cast<size_t>(cy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                frame + static_cast<size_t>(y) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                static_cast<size_t>(x1 - x0) * 4);
                }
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
    effectiveColRange(cur.cols, cur.colStepX, c0, c1);

    st.staticTop = identicalEdgeRun(prev, cur, false, c0, c1);
    st.staticBottom = identicalEdgeRun(prev, cur, true, c0, c1);
    st.topIsBar = edgeIsBar(cur, st.staticTop, false, c0, c1);
    st.bottomIsBar = edgeIsBar(cur, st.staticBottom, true, c0, c1);
    if (st.topIsBar) {
        st.staticTop = refineFixedEdge(cur, st.staticTop, false, c0, c1);
        if (st.staticTop < 6) st.topIsBar = false;
    }
    if (st.bottomIsBar) {
        st.staticBottom = refineFixedEdge(cur, st.staticBottom, true, c0, c1);
        if (st.staticBottom < 6) st.bottomIsBar = false;
    }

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

    // 首 1~2 帧尚未锁定左右静止侧栏时，若单框内一侧大面积静止（如左 40%~60% 聊天栏不动、右侧滚动），
    // 临时将本帧位移匹配的列范围聚焦到实际发生变化的活跃列区间，确保高置信度锁定滚动位移
    if (fixedLeft_ == 0 && fixedRight_ == 0 && c1 - c0 >= 24) {
        const int activeH0 = botB - topB;
        const int yStep0 = std::max(1, activeH0 / 64);
        const int sampleR0 = (activeH0 + yStep0 - 1) / yStep0;
        const int maxDiff0 = std::max(1, sampleR0 / 30);
        const int spanC = c1 - c0;
        std::vector<uint8_t> cStatic(static_cast<size_t>(spanC), 0);
        int movingC = 0;
        for (int i = 0; i < spanC; ++i) {
            int c = c0 + i;
            int diffR = 0;
            for (int y = topB; y < botB; y += yStep0) {
                if (std::abs(static_cast<int>(cur.lum[static_cast<size_t>(y) * cur.cols + c]) -
                             static_cast<int>(prev.lum[static_cast<size_t>(y) * prev.cols + c])) > 6) {
                    ++diffR;
                }
            }
            if (diffR <= maxDiff0) cStatic[static_cast<size_t>(i)] = 1;
            else ++movingC;
        }
        if (movingC >= std::max(8, spanC / 5)) {
            int leadStatic = 0;
            while (leadStatic < spanC && cStatic[static_cast<size_t>(leadStatic)]) ++leadStatic;
            int trailStatic = 0;
            while (trailStatic < spanC - leadStatic && cStatic[static_cast<size_t>(spanC - 1 - trailStatic)]) ++trailStatic;
            int nc0 = c0 + (leadStatic * 8 >= spanC ? leadStatic : 0);
            int nc1 = c1 - (trailStatic * 8 >= spanC ? trailStatic : 0);
            if (nc1 - nc0 >= std::max(8, spanC / 5)) {
                c0 = nc0;
                c1 = nc1;
            }
        }
    }

    const int activeH = botB - topB;
    const int maxShift = std::max(16, (activeH * 90) / 100);
    const int minOverlap = std::max(12, activeH / 10);

    // 预收集 prev 中有前景特征的行，避免等步长采样周期性落进白底文字行间距；
    // 仅当整帧特征行极少 (<5) 时才回退等距抽样，保护刚滚出纯空白页露头 10~20px 稀疏正文
    std::vector<int> featRows;
    featRows.reserve(static_cast<size_t>(activeH));
    for (int y = topB; y < botB; ++y) {
        if (prev.rowHasFeat[static_cast<size_t>(y)]) featRows.push_back(y);
    }
    if (featRows.size() < 5) {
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
        const int activeCols = std::max(1, c1 - c0);
        badScratch_.clear();

        if (!coarseFuzzy && colStep == 1 && activeCols >= kBands * 3) {
            // 精细评分：横向 8 条带空间等权 + IDE 右侧 Minimap 自动豁免
            // 先统计各 Band 每一采样行的失配率，识别右侧连续动态侧栏（如 VS Code Minimap），
            // 同时保证单个高密度动图/表情包不会靠像素数压倒周围大段稀疏细文字
            struct RowBands {
                uint16_t bBad[kBands];
                uint8_t  bValid[kBands];
            };
            std::vector<RowBands> rbList;
            rbList.reserve(static_cast<size_t>(targetRows) + 4);
            int bandTotalRows[kBands]{};
            int bandBadRows[kBands]{};
            int band0GoodRows = 0;

            for (auto it = itLo; it < itHi; it += idxStep) {
                const int yPrev = *it;
                const int yCur = yPrev + shift;
                const uint8_t* pLum  = prev.lum.data() + static_cast<size_t>(yPrev) * prev.cols;
                const uint8_t* cLum  = cur.lum.data()  + static_cast<size_t>(yCur) * cur.cols;
                const uint8_t* pFeat = prev.feat.data() + static_cast<size_t>(yPrev) * prev.cols;
                const uint8_t* cFeat = cur.feat.data()  + static_cast<size_t>(yCur) * cur.cols;
                RowBands rb{};
                bool anyBand = false;
                for (int b = 0; b < kBands; ++b) {
                    int bc0 = c0 + (b * activeCols) / kBands;
                    int bc1 = c0 + ((b + 1) * activeCols) / kBands;
                    int bad = 0, total = 0;
                    for (int c = bc0; c < bc1; ++c) {
                        int d = std::abs(static_cast<int>(cLum[c]) - static_cast<int>(pLum[c]));
                        if (d > kMatchTol) {
                            ++bad;
                            ++total;
                        } else if (cFeat[c] || pFeat[c]) {
                            ++total;
                        }
                    }
                    if (total >= 2) {
                        uint16_t bScore = static_cast<uint16_t>((bad * kBadScale) / total);
                        rb.bBad[b] = bScore;
                        rb.bValid[b] = 1;
                        anyBand = true;
                        ++bandTotalRows[b];
                        if (bScore > 340) ++bandBadRows[b];
                        if (b == 0 && bScore <= 120) ++band0GoodRows;
                    }
                }
                if (anyBand) rbList.push_back(rb);
            }
            if (rbList.size() < 5) return kBadScale;

            // IDE 右侧 Minimap 自动豁免：左侧行号槽/正文 Band 0 高度稳定，且最右侧 1~2 条 Band 持续大面积失配
            bool skipBand[kBands]{};
            const bool leftStable = (bandTotalRows[0] >= 5 && band0GoodRows * 100 >= bandTotalRows[0] * 65);
            if (leftStable) {
                for (int b = kBands - 2; b < kBands; ++b) {
                    if (bandTotalRows[b] >= 5 && bandBadRows[b] * 100 >= bandTotalRows[b] * 75) {
                        skipBand[b] = true;
                    }
                }
            }

            for (const auto& rb : rbList) {
                int sum = 0, cnt = 0;
                for (int b = 0; b < kBands; ++b) {
                    if (rb.bValid[b] && !skipBand[b]) {
                        sum += rb.bBad[b];
                        ++cnt;
                    }
                }
                if (cnt > 0) {
                    badScratch_.push_back(static_cast<uint16_t>(sum / cnt));
                }
            }
            if (badScratch_.size() < 5) return kBadScale;
            return trimmedMeanFixed(badScratch_, dropPct);
        }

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

    // 快路径：横向 8 条带行级 FNV-1a 哈希投票（借鉴 SnapCut ManualScrollFrame.Locate），
    // 为稀疏文字、细线表格与窄选区直接精准提名候选位移并要求唯一性票数支撑
    std::vector<int> seeds;
    {
        const int span = maxShift * 2 + 1;
        std::vector<int> votes(static_cast<size_t>(span), 0);
        std::vector<int> uniqVotes(static_cast<size_t>(span), 0);
        for (int b = 0; b < kBands; ++b) {
            std::unordered_map<uint64_t, std::vector<int>> prevLoc;
            std::unordered_map<uint64_t, int> curCnt;
            prevLoc.reserve(static_cast<size_t>(activeH));
            curCnt.reserve(static_cast<size_t>(activeH));
            for (int y = topB; y < botB; ++y) {
                uint64_t ch = cur.bandHash[static_cast<size_t>(y) * kBands + b];
                if (ch != 0) ++curCnt[ch];
                uint64_t ph = prev.bandHash[static_cast<size_t>(y) * kBands + b];
                if (ph != 0) prevLoc[ph].push_back(y);
            }
            for (int y = topB; y < botB; ++y) {
                uint64_t ch = cur.bandHash[static_cast<size_t>(y) * kBands + b];
                if (ch == 0) continue;
                auto it = prevLoc.find(ch);
                if (it == prevLoc.end() || it->second.size() > 6) continue;
                const int cntPrev = static_cast<int>(it->second.size());
                const bool isUniq = (cntPrev == 1 && curCnt[ch] == 1);
                for (int py : it->second) {
                    int s = y - py; // shift = yCur - yPrev
                    if (s < -maxShift || s > maxShift) continue;
                    int ov = std::min(botB, botB - s) - std::max(topB, topB - s);
                    if (ov < minOverlap) continue;
                    size_t idx = static_cast<size_t>(s + maxShift);
                    votes[idx] += 8 / cntPrev;
                    if (isUniq) uniqVotes[idx] += 8;
                }
            }
        }
        struct VoteCand { int shift; int score; };
        std::vector<VoteCand> vc;
        for (int s = -maxShift; s <= maxShift; ++s) {
            size_t idx = static_cast<size_t>(s + maxShift);
            if (votes[idx] >= 24 && uniqVotes[idx] >= 16) {
                vc.push_back({ s, votes[idx] + uniqVotes[idx] });
            }
        }
        if (!vc.empty()) {
            const size_t kTake = std::min<size_t>(8, vc.size());
            std::partial_sort(vc.begin(), vc.begin() + static_cast<ptrdiff_t>(kTake), vc.end(),
                              [](const VoteCand& a, const VoteCand& b) { return a.score > b.score; });
            for (size_t i = 0; i < kTake && seeds.size() < 4; ++i) {
                bool dup = false;
                for (int ex : seeds) {
                    if (std::abs(ex - vc[i].shift) < 4) { dup = true; break; }
                }
                if (!dup) seeds.push_back(vc[i].shift);
            }
        }
    }

    // 粗搜：步长 2 + 相邻 1px 行包络，100% 覆盖任意整像素锐利文字位移（纯整型，约 0.5ms）
    struct Cand { int shift; int bad; };
    std::vector<Cand> fine;
    fine.reserve(64);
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

    for (size_t i = 0; i < topK; ++i) {
        bool tooClose = false;
        for (int s : seeds) {
            if (std::abs(s - coarse[i].shift) < 6) { tooClose = true; break; }
        }
        if (!tooClose) {
            seeds.push_back(coarse[i].shift);
            if (seeds.size() >= 8) break;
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
    effectiveColRange(cur.cols, cur.colStepX, c0, c1);
    const int activeCols = std::max(1, c1 - c0);

    badScratch_.clear();
    const size_t cStride = static_cast<size_t>(cols_);
    if (colStep == 1 && activeCols >= kBands * 3) {
        struct RowBands {
            uint16_t bBad[kBands];
            uint8_t  bValid[kBands];
        };
        auto evalBandRows = [&](int step) -> int {
            std::vector<RowBands> rbList;
            rbList.reserve(static_cast<size_t>((yEnd - yStart) / std::max(1, step)) + 4);
            int bandTotalRows[kBands]{};
            int bandBadRows[kBands]{};
            int band0GoodRows = 0;

            for (int y = yStart; y < yEnd; y += std::max(1, step)) {
                const int cy = frameTop + y;
                const uint8_t* cLum  = canvasLum_.data()  + static_cast<size_t>(cy) * cStride;
                const uint8_t* cFeat = canvasFeat_.data() + static_cast<size_t>(cy) * cStride;
                const uint8_t* fLum  = cur.lum.data()     + static_cast<size_t>(y) * cStride;
                const uint8_t* fFeat = cur.feat.data()    + static_cast<size_t>(y) * cStride;
                RowBands rb{};
                bool anyBand = false;
                for (int b = 0; b < kBands; ++b) {
                    int bc0 = c0 + (b * activeCols) / kBands;
                    int bc1 = c0 + ((b + 1) * activeCols) / kBands;
                    int bad = 0, total = 0;
                    for (int c = bc0; c < bc1; ++c) {
                        if (std::abs(static_cast<int>(fLum[c]) - static_cast<int>(cLum[c])) > kAnchorTol) {
                            ++bad;
                            ++total;
                        } else if (fFeat[c] || cFeat[c]) {
                            ++total;
                        }
                    }
                    if (total >= 2) {
                        uint16_t bScore = static_cast<uint16_t>((bad * kBadScale) / total);
                        rb.bBad[b] = bScore;
                        rb.bValid[b] = 1;
                        anyBand = true;
                        ++bandTotalRows[b];
                        if (bScore > 340) ++bandBadRows[b];
                        if (b == 0 && bScore <= 130) ++band0GoodRows;
                    }
                }
                if (anyBand) rbList.push_back(rb);
            }
            if (rbList.size() < 5) return kBadScale;

            bool skipBand[kBands]{};
            const bool leftStable = (bandTotalRows[0] >= 5 && band0GoodRows * 100 >= bandTotalRows[0] * 65);
            if (leftStable) {
                for (int b = kBands - 2; b < kBands; ++b) {
                    if (bandTotalRows[b] >= 5 && bandBadRows[b] * 100 >= bandTotalRows[b] * 75) {
                        skipBand[b] = true;
                    }
                }
            }
            badScratch_.clear();
            for (const auto& rb : rbList) {
                int sum = 0, cnt = 0;
                for (int b = 0; b < kBands; ++b) {
                    if (rb.bValid[b] && !skipBand[b]) {
                        sum += rb.bBad[b];
                        ++cnt;
                    }
                }
                if (cnt > 0) badScratch_.push_back(static_cast<uint16_t>(sum / cnt));
            }
            if (badScratch_.size() < 5) return kBadScale;
            return trimmedMeanFixed(badScratch_, 35);
        };
        int res = evalBandRows(rowStep);
        // 若重叠区仅有局部稀疏露头文字导致粗步长未采够 5 行，自动加密至 step=1 复检
        if (res == kBadScale && rowStep > 1 && badScratch_.size() < 5) {
            res = evalBandRows(1);
        }
        return res;
    }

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

// 零内存开销全画布稀疏行哈希跳查（失配猛甩回 5~10+ 屏时 1ms 瞬间精准接回）：
// 直接利用已缓存的 canvasRowHash_（每行 8 字节），抽样 cur 的有纹理行做 O(canvasH) 投票，
// 再对 Top-4 候选做严格唯一性高置信度校验，彻底杜绝重复行误跳。
ScrollStitcher::Placed ScrollStitcher::relocalizeFullCanvas(const FrameProfile& cur) const {
    Placed out{};
    const int cTop = contentTop();
    const int cBot = contentBottom();
    const int contentH = cBot - cTop;
    if (contentH < 24 || canvasH_ < h_ || static_cast<int>(canvasRowHash_.size()) < canvasH_) return out;

    // 建当前帧有纹理行的哈希表（忽略出现超过 4 次的重复模式行）
    std::unordered_map<uint64_t, std::vector<int>> curMap;
    curMap.reserve(static_cast<size_t>(contentH));
    int validRows = 0;
    for (int y = cTop; y < cBot; ++y) {
        uint64_t h = cur.rowHash[static_cast<size_t>(y)];
        if (h == 0) continue;
        auto& v = curMap[h];
        if (v.size() < 5) v.push_back(y);
        ++validRows;
    }
    if (validRows < 8) return out;

    const int minOverlap = std::max(24, (contentH * 2) / 5);
    const int minTop = -(contentH - minOverlap);
    const int maxTop = std::max(0, canvasH_ - cTop - minOverlap);
    std::unordered_map<int, int> votes;
    votes.reserve(256);

    for (int cy = cTop; cy < canvasH_; ++cy) {
        uint64_t ch = canvasRowHash_[static_cast<size_t>(cy)];
        if (ch == 0) continue;
        auto it = curMap.find(ch);
        if (it == curMap.end() || it->second.size() > 4) continue;
        int w = 4 / static_cast<int>(it->second.size());
        for (int fy : it->second) {
            int candTop = cy - fy;
            if (candTop < minTop || candTop > maxTop) continue;
            votes[candTop] += w;
        }
    }
    if (votes.empty()) return out;

    struct VoteTop { int top; int v; };
    std::vector<VoteTop> ranked;
    ranked.reserve(votes.size());
    for (const auto& kv : votes) {
        if (kv.second >= 12) ranked.push_back({ kv.first, kv.second });
    }
    if (ranked.empty()) return out;
    const size_t kTake = std::min<size_t>(8, ranked.size());
    std::partial_sort(ranked.begin(), ranked.begin() + static_cast<ptrdiff_t>(kTake), ranked.end(),
                      [](const VoteTop& a, const VoteTop& b) { return a.v > b.v; });

    // 去重后对 Top-4 候选做精细 canvasBadAt 验证
    struct Verified { int top; int bad; };
    std::vector<Verified> ver;
    const int fineRowStep = std::max(1, contentH / 80);
    for (size_t i = 0; i < kTake && ver.size() < 4; ++i) {
        int baseTop = ranked[i].top;
        bool tooNear = false;
        for (const auto& x : ver) {
            if (std::abs(x.top - baseTop) < 8) { tooNear = true; break; }
        }
        if (tooNear) continue;
        int bestT = baseTop;
        int bestB = kBadScale;
        for (int d = -2; d <= 2; ++d) {
            int t = baseTop + d;
            if (t < minTop || t > maxTop) continue;
            int b = canvasBadAt(cur, t, fineRowStep, 1);
            if (b < bestB) { bestB = b; bestT = t; }
        }
        ver.push_back({ bestT, bestB });
    }
    if (ver.empty()) return out;
    std::sort(ver.begin(), ver.end(), [](const Verified& a, const Verified& b) { return a.bad < b.bad; });

    const Verified best = ver[0];
    int secondBad = kBadScale;
    for (size_t j = 1; j < ver.size(); ++j) {
        if (std::abs(ver[j].top - best.top) >= 8) {
            secondBad = ver[j].bad;
            break;
        }
    }
    // 严格门槛：全画布跳查必须极高置信度且唯一，绝不误跳
    if (best.bad <= 135 && (secondBad - best.bad >= 45 || (ver.size() == 1 && best.bad <= 95))) {
        out.ok = true;
        out.top = best.top;
    }
    return out;
}

// 整屏纯空白页桥接（借鉴 SnapCut LocateAcrossBlank）：
// 滚入全白/纯色页时不分配伪空白、不报错失配，等新正文露头后再结合滚轮标定距离一次性补齐真实空白并无缝续接。
bool ScrollStitcher::tryBridgeBlank(const uint8_t* frame, FrameProfile& cur, int expectedDeltaPos) {
    if (!prev_.isBlank && !cur.isBlank && !inBlankBridge_) return false;
    const int cTop = contentTop();
    const int cBot = contentBottom();
    const int contentH = std::max(1, cBot - cTop);
    const int minOverlap = std::max(12, contentH / 8);

    // 情况 A：当前帧是整屏纯色空白页
    if (cur.isBlank) {
        int dir = (expectedDeltaPos != 0) ? (expectedDeltaPos > 0 ? 1 : -1)
                : (haveShift_ && lastShift_ != 0 ? (lastShift_ < 0 ? 1 : -1) : 1);
        int edgeLumPrev = (dir > 0) ? prev_.blankLumBot : prev_.blankLumTop;
        int edgeRunPrev = (dir > 0) ? prev_.blankBottomRun : prev_.blankTopRun;
        if (!inBlankBridge_) {
            // 仅当上一帧对应出边确实也是同色空白（证明视觉连续）才允许进入空白桥接态
            if (std::abs(edgeLumPrev - static_cast<int>(cur.blankLumTop)) > 6 || edgeRunPrev < minOverlap) {
                return false;
            }
            inBlankBridge_ = true;
            blankBridgeTravel_ = 0;
            blankBridgeColor_ = cur.blankColorBgra;
        } else {
            if (std::abs(static_cast<int>(prev_.blankLumTop) - static_cast<int>(cur.blankLumTop)) > 6) {
                return false;
            }
        }
        int step = expectedDeltaPos;
        if (step == 0) {
            // 无滚轮标定时（如离线回放），按刚好滚出上一帧非空白区的最小步进暂估
            step = (dir > 0) ? std::max(16, contentH - edgeRunPrev) : -std::max(16, contentH - edgeRunPrev);
        } else {
            step = std::clamp(step, -(contentH - minOverlap), contentH - minOverlap);
        }
        blankBridgeTravel_ = std::clamp(blankBridgeTravel_ + step, -contentH * 6, contentH * 6);
        lostMotion_ = 0;
        lost_ = false;
        setBaseline(std::move(cur), frame);
        return true;
    }

    // 情况 B：正在离开整屏空白页，新正文刚刚露头
    if (inBlankBridge_) {
        const int dir = (blankBridgeTravel_ != 0) ? (blankBridgeTravel_ > 0 ? 1 : -1)
                      : (expectedDeltaPos >= 0 ? 1 : -1);
        const int entryRun = (dir > 0) ? cur.blankTopRun : cur.blankBottomRun;
        const int entryLum = (dir > 0) ? cur.blankLumTop : cur.blankLumBot;
        if (entryRun < minOverlap || std::abs(entryLum - static_cast<int>(prev_.blankLumTop)) > 6) {
            inBlankBridge_ = false;
            blankBridgeTravel_ = 0;
            return false;
        }
        int exitStep = expectedDeltaPos;
        if (exitStep == 0 || (exitStep > 0) != (dir > 0)) {
            exitStep = dir * std::max(16, contentH - entryRun);
        } else {
            exitStep = std::clamp(exitStep, -(contentH - minOverlap), contentH - minOverlap);
        }
        const int totalDelta = blankBridgeTravel_ + exitStep;
        inBlankBridge_ = false;
        blankBridgeTravel_ = 0;

        if (dir > 0 && totalDelta > 0) {
            const int targetTop = pos_ + totalDelta;
            const int oldCanvasH = canvasH_;
            const int newH = std::min(maxRows_, std::max(canvasH_, targetTop + cBot));
            if (newH > canvasH_) {
                canvas_.resize(static_cast<size_t>(newH) * rowBytes_);
                canvasLum_.resize(static_cast<size_t>(newH) * static_cast<size_t>(cols_), prev_.blankLumTop);
                canvasFeat_.resize(static_cast<size_t>(newH) * static_cast<size_t>(cols_), 0);
                canvasRowHash_.resize(static_cast<size_t>(newH), 0);
                canvasStatic_.resize(static_cast<size_t>(newH) * static_cast<size_t>(maskCols_), 0);
                // 先用连续纯空白背景色填充过渡空隙，再把新正文写到落点
                for (int y = oldCanvasH; y < newH; ++y) {
                    auto* dst = reinterpret_cast<uint32_t*>(canvas_.data() + static_cast<size_t>(y) * rowBytes_);
                    std::fill(dst, dst + w_, blankBridgeColor_);
                }
                canvasH_ = newH;
                if (fixedBottom_ > 0) bottomBarTrimmed_ = true;
            }
            pos_ = predicted_ = targetTop;
            growDown(frame, cur);
            lostMotion_ = 0;
            lost_ = false;
            tailRefreshed_ = false;
            setBaseline(std::move(cur), frame);
            return true;
        }
        if (dir < 0 && totalDelta < 0) {
            const int targetTop = pos_ + totalDelta;
            const int needGrow = (targetTop < 0) ? std::min(-targetTop, std::max(0, maxRows_ - canvasH_)) : 0;
            if (needGrow > 0) {
                const int oldH = canvasH_;
                const int newH = oldH + needGrow;
                canvas_.resize(static_cast<size_t>(newH) * rowBytes_);
                canvasLum_.resize(static_cast<size_t>(newH) * static_cast<size_t>(cols_));
                canvasFeat_.resize(static_cast<size_t>(newH) * static_cast<size_t>(cols_));
                canvasRowHash_.resize(static_cast<size_t>(newH));
                canvasStatic_.resize(static_cast<size_t>(newH) * static_cast<size_t>(maskCols_), 0);
                const int moveRows = std::max(0, oldH - cTop);
                if (moveRows > 0) {
                    std::memmove(canvas_.data() + static_cast<size_t>(cTop + needGrow) * rowBytes_,
                                 canvas_.data() + static_cast<size_t>(cTop) * rowBytes_,
                                 static_cast<size_t>(moveRows) * rowBytes_);
                    const size_t cStride = static_cast<size_t>(cols_);
                    std::memmove(canvasLum_.data() + static_cast<size_t>(cTop + needGrow) * cStride,
                                 canvasLum_.data() + static_cast<size_t>(cTop) * cStride,
                                 static_cast<size_t>(moveRows) * cStride);
                    std::memmove(canvasFeat_.data() + static_cast<size_t>(cTop + needGrow) * cStride,
                                 canvasFeat_.data() + static_cast<size_t>(cTop) * cStride,
                                 static_cast<size_t>(moveRows) * cStride);
                    std::memmove(canvasRowHash_.data() + static_cast<size_t>(cTop + needGrow),
                                 canvasRowHash_.data() + static_cast<size_t>(cTop),
                                 static_cast<size_t>(moveRows) * sizeof(uint64_t));
                    const size_t mStride = static_cast<size_t>(maskCols_);
                    std::memmove(canvasStatic_.data() + static_cast<size_t>(cTop + needGrow) * mStride,
                                 canvasStatic_.data() + static_cast<size_t>(cTop) * mStride,
                                 static_cast<size_t>(moveRows) * mStride);
                }
                for (int y = cTop; y < cTop + needGrow; ++y) {
                    auto* dst = reinterpret_cast<uint32_t*>(canvas_.data() + static_cast<size_t>(y) * rowBytes_);
                    std::fill(dst, dst + w_, blankBridgeColor_);
                    std::fill(canvasLum_.data() + static_cast<size_t>(y) * cols_,
                              canvasLum_.data() + static_cast<size_t>(y + 1) * cols_, prev_.blankLumTop);
                    std::fill(canvasFeat_.data() + static_cast<size_t>(y) * cols_,
                              canvasFeat_.data() + static_cast<size_t>(y + 1) * cols_, static_cast<uint8_t>(0));
                    canvasRowHash_[static_cast<size_t>(y)] = 0;
                }
                canvasH_ = newH;
                pos_ = predicted_ = targetTop + needGrow;
            } else {
                pos_ = predicted_ = targetTop;
            }
            growUp(frame, cur);
            lostMotion_ = 0;
            lost_ = false;
            tailRefreshed_ = false;
            setBaseline(std::move(cur), frame);
            return true;
        }
    }
    return false;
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
        canvasRowHash_.resize(static_cast<size_t>(newH), 0);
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
    const int ax0 = activePixelX0();
    const int ax1 = activePixelX1();
    const bool hasSideBar = (fixedLeft_ > 0 || fixedRight_ > 0);
    for (int r = 0; r < copyRows; ++r) {
        const int sy = srcStart + r;
        const int dy = dstStart + r;
        const bool isNewRow = (dy >= oldH);
        const uint8_t* fMask = frameStatic_.data() + static_cast<size_t>(sy) * mStride;
        uint8_t* cMask = canvasStatic_.data() + static_cast<size_t>(dy) * mStride;
        if (isNewRow) {
            if (!hasSideBar) {
                std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_,
                            frame + static_cast<size_t>(sy) * rowBytes_,
                            rowBytes_);
            } else {
                std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(ax0) * 4,
                            frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(ax0) * 4,
                            static_cast<size_t>(ax1 - ax0) * 4);
                fillStaticSideRow(dy);
            }
            std::memcpy(cMask, fMask, mStride);
            syncCanvasCache(dy, sy, 1, cur);
        } else {
            bool anyStatic = false;
            for (int bx = 0; bx < maskCols_; ++bx) {
                if (fMask[bx]) { anyStatic = true; break; }
            }
            if (!anyStatic) {
                if (!hasSideBar) {
                    std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_,
                                frame + static_cast<size_t>(sy) * rowBytes_,
                                rowBytes_);
                } else {
                    std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(ax0) * 4,
                                frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(ax0) * 4,
                                static_cast<size_t>(ax1 - ax0) * 4);
                    fillStaticSideRow(dy);
                }
                std::fill(cMask, cMask + mStride, static_cast<uint8_t>(0));
                syncCanvasCache(dy, sy, 1, cur);
            } else {
                for (int bx = 0; bx < maskCols_; ++bx) {
                    if (!fMask[bx]) {
                        const int x0 = std::max(ax0, bx * 8);
                        const int x1 = std::min(ax1, bx * 8 + 8);
                        if (x1 > x0) {
                            std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                        frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                        static_cast<size_t>(x1 - x0) * 4);
                        }
                        cMask[bx] = 0;
                    }
                }
                if (hasSideBar) fillStaticSideRow(dy);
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
            canvasRowHash_.resize(static_cast<size_t>(newH), 0);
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
                std::memmove(canvasRowHash_.data() + static_cast<size_t>(cTop + grow),
                             canvasRowHash_.data() + static_cast<size_t>(cTop),
                             static_cast<size_t>(moveRows) * sizeof(uint64_t));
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
    const int ax0 = activePixelX0();
    const int ax1 = activePixelX1();
    const bool hasSideBar = (fixedLeft_ > 0 || fixedRight_ > 0);
    for (int r = 0; r < copyRows; ++r) {
        const int sy = srcStart + r;
        const int dy = dstStart + r;
        const bool isNewRow = (dy < cTop + grow);
        const uint8_t* fMask = frameStatic_.data() + static_cast<size_t>(sy) * mStride;
        uint8_t* cMask = canvasStatic_.data() + static_cast<size_t>(dy) * mStride;
        if (isNewRow) {
            if (!hasSideBar) {
                std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_,
                            frame + static_cast<size_t>(sy) * rowBytes_,
                            rowBytes_);
            } else {
                std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(ax0) * 4,
                            frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(ax0) * 4,
                            static_cast<size_t>(ax1 - ax0) * 4);
                fillStaticSideRow(dy);
            }
            std::memcpy(cMask, fMask, mStride);
            syncCanvasCache(dy, sy, 1, cur);
        } else {
            for (int bx = 0; bx < maskCols_; ++bx) {
                if (!fMask[bx]) {
                    const int x0 = std::max(ax0, bx * 8);
                    const int x1 = std::min(ax1, bx * 8 + 8);
                    if (x1 > x0) {
                        std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                    frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                    static_cast<size_t>(x1 - x0) * 4);
                    }
                    cMask[bx] = 0;
                }
            }
            if (hasSideBar) fillStaticSideRow(dy);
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
    if (grow > 0 && hasSideBar) {
        // 向上扩展画布后，确保静止侧栏始终唯一锁定在最顶部首屏 [0, h_)，下方平滑纯色延展
        sanitizeCanvasSideBars();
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

bool ScrollStitcher::feedFrame(const uint32_t* bgraTopDown, int expectedDeltaPos) {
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
        canvasRowHash_.resize(static_cast<size_t>(canvasH_), 0);
        canvasStatic_.assign(static_cast<size_t>(canvasH_) * static_cast<size_t>(maskCols_), 0);
        std::fill(frameStatic_.begin(), frameStatic_.end(), static_cast<uint8_t>(0));
        std::memcpy(canvas_.data(), frame, static_cast<size_t>(h_) * rowBytes_);
        std::memcpy(initFramePixels_.data(), frame, static_cast<size_t>(h_) * rowBytes_);
        syncCanvasCache(0, 0, h_, cur);
        pos_ = predicted_ = dirtyFromRow_ = 0;
        tailRefreshed_ = true;
        setBaseline(std::move(cur), frame);
        return true;
    }

    if (cur.sameAs(prev_)) {
        // 若正在纯空白页内且持续收到新滚轮输入，仍按期望步进累积暂定穿行距离
        if (inBlankBridge_ && cur.isBlank && expectedDeltaPos != 0) {
            const int cH = std::max(1, contentBottom() - contentTop());
            const int minOv = std::max(12, cH / 8);
            int step = std::clamp(expectedDeltaPos, -(cH - minOv), cH - minOv);
            blankBridgeTravel_ = std::clamp(blankBridgeTravel_ + step, -cH * 6, cH * 6);
        }
        return false;
    }

    // 整屏纯色空白页桥接：滚入/穿过/离开整屏空白页时无缝衔接，不误报失配
    if (prev_.isBlank || cur.isBlank || inBlankBridge_) {
        if (tryBridgeBlank(frame, cur, expectedDeltaPos)) {
            return true;
        }
    }

    cur.markChanged(prev_);
    int hintShift = haveShift_ ? lastShift_ : 0;
    bool useHint = haveShift_;
    if (expectedDeltaPos != 0) {
        hintShift = -expectedDeltaPos;
        useHint = true;
    }
    Step st = matchStep(prev_, cur, hintShift, useHint);

    if (st.confident && st.shift == 0) {
        setBaseline(std::move(cur), frame);
        return false;
    }

    if (st.confident) {
        updateBands(st);
        detectStaticSideBars(frame, st.shift);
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

    // 帧间位移置信度不足时，先在受限窗口内尝试重定位到画布；
    // 若用户猛甩回多屏之外超出局部窗口，再启用 1ms 全画布稀疏行哈希跳查精准重连
    Placed recovered = scanAround(cur, predicted_, std::min(canvasH_, std::max(h_ * 2, 320)));
    if (!recovered.ok && canvasH_ > h_ * 2) {
        recovered = relocalizeFullCanvas(cur);
    }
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
        const int ax0 = activePixelX0();
        const int ax1 = activePixelX1();
        const bool hasSideBar = (fixedLeft_ > 0 || fixedRight_ > 0);
        for (int r = 0; r < copyRows; ++r) {
            const int sy = cTop + r;
            const int dy = dstStart + r;
            const uint8_t* fMask = frameStatic_.data() + static_cast<size_t>(sy) * mStride;
            uint8_t* cMask = canvasStatic_.data() + static_cast<size_t>(dy) * mStride;
            for (int bx = 0; bx < maskCols_; ++bx) {
                // 静止刷新跳过屏幕固定悬浮物格与静止侧栏，避免停稳瞬间印入重影
                if (!fMask[bx]) {
                    const int x0 = std::max(ax0, bx * 8);
                    const int x1 = std::min(ax1, bx * 8 + 8);
                    if (x1 > x0) {
                        std::memcpy(canvas_.data() + static_cast<size_t>(dy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                    frame + static_cast<size_t>(sy) * rowBytes_ + static_cast<size_t>(x0) * 4,
                                    static_cast<size_t>(x1 - x0) * 4);
                    }
                    cMask[bx] = 0;
                }
            }
            if (hasSideBar) fillStaticSideRow(dy);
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
            canvasRowHash_.resize(static_cast<size_t>(canvasH_), 0);
            canvasStatic_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(maskCols_), 0);
            std::memcpy(canvas_.data() + static_cast<size_t>(oldH) * rowBytes_,
                        prevPixels_.data() + static_cast<size_t>(rest) * rowBytes_,
                        static_cast<size_t>(add) * rowBytes_);
            if (fixedLeft_ > 0 || fixedRight_ > 0) {
                for (int y = oldH; y < canvasH_; ++y) fillStaticSideRow(y);
            }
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
            canvasRowHash_.resize(static_cast<size_t>(canvasH_), 0);
            canvasStatic_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(maskCols_), 0);
            std::memcpy(canvas_.data() + static_cast<size_t>(oldH) * rowBytes_,
                        prevPixels_.data() + static_cast<size_t>(srcStart) * rowBytes_,
                        static_cast<size_t>(add) * rowBytes_);
            if (fixedLeft_ > 0 || fixedRight_ > 0) {
                for (int y = oldH; y < canvasH_; ++y) fillStaticSideRow(y);
            }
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

namespace {
ScrollCaptureSession* gActiveScrollSession = nullptr;
} // namespace

LRESULT CALLBACK ScrollCaptureSession::wheelHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && wp == WM_MOUSEWHEEL && gActiveScrollSession && gActiveScrollSession->active_) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        int delta = static_cast<short>(HIWORD(ms->mouseData));
        if (delta != 0) {
            auto* self = gActiveScrollSession;
            // 方向反转时立即丢弃旧方向残余，避免净值抵消误判方向（借鉴 SnapCut ScrollWheelMotionTracker）
            if (self->pendingWheelDelta_ != 0 && ((self->pendingWheelDelta_ > 0) != (delta > 0))) {
                self->pendingWheelDelta_ = delta;
            } else {
                self->pendingWheelDelta_ = std::clamp(self->pendingWheelDelta_ + delta, -4800, 4800);
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void ScrollCaptureSession::installWheelHook(bool enable) {
    if (enable) {
        gActiveScrollSession = this;
        if (!wheelHook_) {
            wheelHook_ = SetWindowsHookExW(WH_MOUSE_LL, wheelHookProc, hInst_, 0);
        }
    } else {
        if (wheelHook_) {
            UnhookWindowsHookEx(wheelHook_);
            wheelHook_ = nullptr;
        }
        if (gActiveScrollSession == this) {
            gActiveScrollSession = nullptr;
        }
    }
}

void ScrollCaptureSession::stopAutoScroll() {
    autoScroll_ = false;
    autoRecovering_ = false;
    autoStepsSinceFrame_ = 0;
    autoStationaryDelta_ = 0;
    autoStationarySinceMs_ = 0;
    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerAutoScroll);
    }
}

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
    autoStepsSinceFrame_ = 0;
    autoStationaryDelta_ = 0;
    autoStationarySinceMs_ = 0;
    lastAutoTickMs_ = 0;
    autoSignedWheelSent_ = 0;
    autoRecoverRounds_ = 0;
    autoRecoverStepsInRound_ = 0;
    autoRecoverBaseRows_ = 0;
    autoRecovering_ = false;
    pendingWheelDelta_ = 0;
    pxPerWheelDelta_ = std::clamp(static_cast<double>(h) / (6.0 * 120.0), 0.25, 2.5);
    pxPerWheelCalibrated_ = false;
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
    installWheelHook(true);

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
    stopAutoScroll();
    installWheelHook(false);
    ocrBusy_ = false;
    readingOcr_ = false;
    ocrSeq_++;

    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerGrab);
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
            stopAutoScroll();
            InvalidateRect(barHwnd_, nullptr, FALSE);
        }
    }

    bool wasFirst = stitcher_.isFirst();
    bool wasLost = stitcher_.isLost();
    int prevRows = stitcher_.rows();
    int prevPos = stitcher_.pos();

    // 取出本采样周期内累计的滚轮增量并换算期望画布坐标位移（Windows 向下滚为负 delta -> 画布 pos 增大为正）
    const int wheelDelta = pendingWheelDelta_;
    int expectedDeltaPos = 0;
    if (wheelDelta != 0) {
        expectedDeltaPos = static_cast<int>(std::lround(-static_cast<double>(wheelDelta) * pxPerWheelDelta_));
    }

    bool frameReady = grabFrame();
    // 每次采帧周期完成均释放自动滚动背压预算，保证自动滚动与实际采样节奏严格闭环
    autoStepsSinceFrame_ = 0;

    if (!frameReady || !stitcher_.feedFrame(shotBits_, expectedDeltaPos)) {
        if (frameReady && wheelDelta != 0 && stitcher_.isLost() == false && quietTicks_ > 2) {
            // 连续静止帧不再无限积压过期滚轮
            pendingWheelDelta_ = 0;
        }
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

    // 根据真实测得位移用 EMA 标定“每单位滚轮对应像素数”（仅同向有效位移参与更新）
    const int actualDeltaPos = stitcher_.pos() - prevPos;
    if (wheelDelta != 0 && actualDeltaPos != 0 &&
        ((wheelDelta < 0 && actualDeltaPos > 0) || (wheelDelta > 0 && actualDeltaPos < 0))) {
        double obs = std::clamp(std::abs(static_cast<double>(actualDeltaPos)) /
                                std::max(1.0, std::abs(static_cast<double>(wheelDelta))),
                                0.05, 4.0);
        pxPerWheelDelta_ = pxPerWheelCalibrated_ ? (pxPerWheelDelta_ * 0.7 + obs * 0.3) : obs;
        pxPerWheelCalibrated_ = true;
        pendingWheelDelta_ = 0;
    } else if (actualDeltaPos != 0) {
        pendingWheelDelta_ = 0;
    }

    if (quietTicks_ >= kQuietSlowAfter || wasFirst) {
        SetTimer(barHwnd_, kTimerGrab, kTickActiveMs, nullptr);
    }
    quietTicks_ = 0;

    if (stitcher_.rows() > prevRows) {
        autoStationaryDelta_ = 0;
        autoStationarySinceMs_ = 0;
        // 仅当画布实际增长 >= 24 行时才补充失配恢复预算，防死循环反复回退（借鉴 SnapCut）
        if (stitcher_.rows() - autoRecoverBaseRows_ >= 24) {
            autoRecoverRounds_ = 0;
            autoRecoverBaseRows_ = stitcher_.rows();
        }
    }
    if (autoScroll_) {
        if (stitcher_.isFull()) {
            stopAutoScroll();
        } else if (stitcher_.isLost()) {
            if (!autoRecovering_) {
                if (autoRecoverRounds_ < 2 && autoSignedWheelSent_ < 0) {
                    autoRecovering_ = true;
                    autoRecoverStepsInRound_ = 0;
                    ++autoRecoverRounds_;
                } else {
                    stopAutoScroll();
                }
            }
        } else if (autoRecovering_) {
            // 微回退已成功接回原画布，恢复正常向下自动滚动
            autoRecovering_ = false;
            autoRecoverStepsInRound_ = 0;
            autoStationaryDelta_ = 0;
            autoStationarySinceMs_ = 0;
        }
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
    if (stitcher_.isFull()) {
        stopAutoScroll();
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }
    // 绝不再次拉扯光标：用户一旦把鼠标移出选区（包括移向底部控制条），立即自动停止滚动，彻底杜绝抢鼠标
    POINT cur{};
    GetCursorPos(&cur);
    if (!PtInRect(&screenRc_, cur)) {
        stopAutoScroll();
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }

    // 单调节拍护栏：卡顿迟到后跳过追赶突刺，每拍最多发 1 个微步
    const ULONGLONG now = GetTickCount64();
    if (lastAutoTickMs_ != 0 && now < lastAutoTickMs_ + (kAutoScrollMs / 2)) {
        return;
    }
    lastAutoTickMs_ = now;

    // 失配有限回退恢复分支（每轮最多 3 拍受限反向滚轮，且不超过已下滚总量 + 240 余量）
    if (autoRecovering_) {
        if (!stitcher_.isLost()) {
            autoRecovering_ = false;
            autoRecoverStepsInRound_ = 0;
        } else {
            const int availBack = (-autoSignedWheelSent_) + 240;
            if (autoRecoverStepsInRound_ >= 3 || availBack <= 0) {
                if (autoRecoverRounds_ < 2 && availBack > 0) {
                    ++autoRecoverRounds_;
                    autoRecoverStepsInRound_ = 0;
                } else {
                    stopAutoScroll();
                    InvalidateRect(barHwnd_, nullptr, FALSE);
                    return;
                }
            }
            const int backDelta = std::min(60, availBack);
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = static_cast<DWORD>(backDelta);
            SendInput(1, &in, sizeof(in));
            autoSignedWheelSent_ += backDelta;
            ++autoRecoverStepsInRound_;
            return;
        }
    }

    if (stitcher_.isLost()) {
        stopAutoScroll();
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }

    // 背压流控：未采样前最多发送 stepLimit 个微步，确保慢电脑/复杂网页绝不滚穿重叠区
    const int fh = stitcher_.frameHeight();
    const int stepLimit = std::clamp(fh / 60, 2, 8);
    if (autoStepsSinceFrame_ >= stepLimit) {
        return;
    }

    // 双重触底确认：持续发轮 >= 360 delta 且 >= 450ms 画布无新内容才确认到底自动停止
    if (autoStationarySinceMs_ == 0) {
        autoStationarySinceMs_ = now;
    } else if (autoStationaryDelta_ >= kAutoStationaryMinDelta &&
               now - autoStationarySinceMs_ >= kAutoStationaryMinMs) {
        stopAutoScroll();
        InvalidateRect(barHwnd_, nullptr, FALSE);
        return;
    }

    const int microDelta = (fh < 360) ? -18 : ((fh < 720) ? -kAutoWheelMicro : -30);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    in.mi.mouseData = static_cast<DWORD>(microDelta);
    SendInput(1, &in, sizeof(in));
    ++autoStepsSinceFrame_;
    autoSignedWheelSent_ += microDelta;
    autoStationaryDelta_ += std::abs(microDelta);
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
            COLORREF fillCol = active ? RGB(2, 132, 199) : RGB(51, 65, 85);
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
        if (!autoScroll_) {
            autoScroll_ = true;
            autoRecovering_ = false;
            autoStepsSinceFrame_ = 0;
            autoStationaryDelta_ = 0;
            autoStationarySinceMs_ = 0;
            lastAutoTickMs_ = 0;
            autoSignedWheelSent_ = 0;
            autoRecoverRounds_ = 0;
            autoRecoverStepsInRound_ = 0;
            autoRecoverBaseRows_ = stitcher_.rows();
            // 点击开启后立即自动把光标移入选区中心并马上起滚，无需用户手动把鼠标挪进去
            hoverBtn_ = downBtn_ = -1;
            POINT center{ (screenRc_.left + screenRc_.right) / 2, (screenRc_.top + screenRc_.bottom) / 2 };
            SetCursorPos(center.x, center.y);
            SetTimer(barHwnd_, kTimerAutoScroll, kAutoScrollMs, nullptr);
            onAutoScrollTick();
        } else {
            stopAutoScroll();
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

    // 用例 7：IDE 代码编辑器 + 右侧 18% 通栏动态 Minimap 干扰测试（验证 8 Band 空间等权 + Minimap 自动豁免）
    {
        constexpr int W7 = 640;
        constexpr int H7 = 400;
        constexpr int BODY7_H = 1200;
        constexpr int MINI_X = 520; // 右侧 18.75% 模拟 VS Code 动态小地图

        std::vector<uint32_t> codeDoc(static_cast<size_t>(W7) * BODY7_H, 0xFF1E1E1Eu);
        for (int y = 0; y < BODY7_H; ++y) {
            int line = y / 20;
            int inL = y % 20;
            // 左侧行号槽 [8, 56)
            if (inL >= 4 && inL < 16) {
                uint32_t gseed = static_cast<uint32_t>(line * 1103515245u + inL * 31u + 7u);
                for (int x = 10; x < 48; ++x) {
                    gseed = gseed * 1664525u + 1013904223u;
                    if (((gseed >> 24) & 3u) == 0) {
                        codeDoc[static_cast<size_t>(y) * W7 + x] = 0xFF9CA3AFu;
                    }
                }
                // 中间代码区 [70, MINI_X - 16)
                int indent = ((line * 13) % 5) * 16;
                int rightLim = MINI_X - 24 - static_cast<int>((line * 71) % 180);
                uint32_t cseed = static_cast<uint32_t>(line * 2654435761u + inL * 97u + 19u);
                for (int x = 70 + indent; x < rightLim; ++x) {
                    cseed = cseed * 1664525u + 1013904223u;
                    if (((cseed >> 23) & 3u) != 0 && ((x + line * 3) % 7 != 0)) {
                        uint8_t r = static_cast<uint8_t>(110 + ((cseed >> 16) & 0x7F));
                        uint8_t g = static_cast<uint8_t>(150 + ((cseed >> 8) & 0x5F));
                        uint8_t b = static_cast<uint8_t>(180 + (cseed & 0x4F));
                        codeDoc[static_cast<size_t>(y) * W7 + x] =
                            0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | b;
                    }
                }
            }
        }

        ScrollStitcher st7;
        if (!st7.init(W7, H7)) return 110;
        std::vector<uint32_t> f7(static_cast<size_t>(W7) * H7);
        const int maxOff7 = BODY7_H - H7;
        int stepIdx = 0;
        for (int off = 0; ; off += 85, ++stepIdx) {
            int curOff = std::min(off, maxOff7);
            std::memcpy(f7.data(), codeDoc.data() + static_cast<size_t>(curOff) * W7,
                        static_cast<size_t>(H7) * W7 * 4);
            // 右侧通栏 Minimap 以不同速率滚动并带动态高亮视口块，蓄意干扰整行匹配
            for (int y = 0; y < H7; ++y) {
                uint32_t* row = f7.data() + static_cast<size_t>(y) * W7;
                bool hl = (y >= (stepIdx * 28) % (H7 - 60) && y < (stepIdx * 28) % (H7 - 60) + 60);
                for (int x = MINI_X; x < W7; ++x) {
                    uint32_t s = static_cast<uint32_t>((y + stepIdx * 17) * 37u + x * 13u);
                    bool dot = ((s % 5u) == 0);
                    row[x] = hl ? (dot ? 0xFF60A5FAu : 0xFF334155u) : (dot ? 0xFF94A3B8u : 0xFF18181Bu);
                }
            }
            st7.feedFrame(f7.data());
            if (curOff == maxOff7) break;
        }
        st7.finish();
        if (st7.rows() != BODY7_H) return 111;
        ImageBuffer out7 = st7.snapshotImage();
        const auto* px7 = reinterpret_cast<const uint32_t*>(out7.pixels.data());
        for (int y = 0; y < BODY7_H; ++y) {
            if (std::memcmp(px7 + static_cast<size_t>(y) * W7,
                            codeDoc.data() + static_cast<size_t>(y) * W7,
                            static_cast<size_t>(MINI_X - 8) * 4) != 0) {
                return 112;
            }
        }
    }

    // 用例 8：固定顶栏 + 紧贴正文大片留白的分割线精切测试（验证 refineFixedEdge 不吞正文顶部白边）
    {
        constexpr int W8 = 480;
        constexpr int H8 = 400;
        constexpr int BAR8 = 36;
        constexpr int MARGIN8 = 44; // 顶栏下方紧贴 44px 纯白正文页边距
        constexpr int BODY8_H = 1100;
        const int viewB8 = H8 - BAR8;

        std::vector<uint32_t> doc8(static_cast<size_t>(W8) * BODY8_H, 0xFFFFFFFFu);
        for (int y = MARGIN8; y < BODY8_H; ++y) {
            int line = (y - MARGIN8) / 22;
            int inL = (y - MARGIN8) % 22;
            if (inL >= 4 && inL < 16) {
                uint32_t s = static_cast<uint32_t>(line * 2654435761u + inL * 89u + 11u);
                for (int x = 30; x < W8 - 40 - static_cast<int>((line * 41) % 120); ++x) {
                    s = s * 1664525u + 1013904223u;
                    if (((s >> 24) & 3u) != 0) doc8[static_cast<size_t>(y) * W8 + x] = 0xFF222222u;
                }
            }
        }

        ScrollStitcher st8;
        if (!st8.init(W8, H8)) return 120;
        std::vector<uint32_t> f8(static_cast<size_t>(W8) * H8);
        const int maxOff8 = BODY8_H - viewB8;
        // 第一步仅滚 16px（此时顶部 44px 留白里仍有 28px 静止未变，旧算法可能误吞留白进固定栏）
        for (int off : { 0, 16, 120, 240, 360, 480, 600, maxOff8 }) {
            int curOff = std::min(off, maxOff8);
            for (int y = 0; y < BAR8; ++y) {
                for (int x = 0; x < W8; ++x) {
                    bool title = (y >= 10 && y < 24 && x >= 20 && x < 180 && ((x + y) % 3 != 0));
                    f8[static_cast<size_t>(y) * W8 + x] = title ? 0xFFE2E8F0u : 0xFF1E293Bu;
                }
            }
            std::memcpy(f8.data() + static_cast<size_t>(BAR8) * W8,
                        doc8.data() + static_cast<size_t>(curOff) * W8,
                        static_cast<size_t>(viewB8) * W8 * 4);
            st8.feedFrame(f8.data());
        }
        st8.finish();
        if (st8.rows() != BAR8 + BODY8_H) return 121;
    }

    // 用例 9：整屏纯白空白页跨页桥接测试（验证穿过 >1 屏纯白区域时不报错失配且完整接续下段正文）
    {
        constexpr int W9 = 440;
        constexpr int H9 = 360;
        constexpr int TOP_TEXT_H = 420;
        constexpr int BLANK_H = 460; // 超过视口高度 360px，必然出现整屏全白帧
        constexpr int BOT_TEXT_H = 420;
        constexpr int TOTAL9_H = TOP_TEXT_H + BLANK_H + BOT_TEXT_H;

        std::vector<uint32_t> doc9(static_cast<size_t>(W9) * TOTAL9_H, 0xFFFFFFFFu);
        auto paintTextBlock = [&](int y0, int y1, uint32_t salt) {
            for (int y = y0; y < y1; ++y) {
                int line = y / 20, inL = y % 20;
                if (inL >= 4 && inL < 15) {
                    uint32_t s = static_cast<uint32_t>(line * 2654435761u + inL * 67u + salt);
                    for (int x = 24; x < W9 - 36 - static_cast<int>((line * 37) % 100); ++x) {
                        s = s * 1664525u + 1013904223u;
                        if (((s >> 24) & 3u) != 0) doc9[static_cast<size_t>(y) * W9 + x] = 0xFF1F2937u;
                    }
                }
            }
        };
        paintTextBlock(16, TOP_TEXT_H - 16, 101u);
        paintTextBlock(TOP_TEXT_H + BLANK_H + 16, TOTAL9_H - 16, 997u);

        ScrollStitcher st9;
        if (!st9.init(W9, H9)) return 130;
        const int maxOff9 = TOTAL9_H - H9;
        int prevOff = 0;
        for (int off = 0; ; off += 110) {
            int curOff = std::min(off, maxOff9);
            int expDelta = curOff - prevOff;
            st9.feedFrame(doc9.data() + static_cast<size_t>(curOff) * W9, expDelta);
            prevOff = curOff;
            if (curOff == maxOff9) break;
        }
        st9.finish();
        if (st9.isLost()) return 131;
        if (std::abs(st9.rows() - TOTAL9_H) > 4) return 132;
    }

    // 用例 10：10 屏长文档猛甩回滚到第 2 屏（远超局部 ±2h 窗口）全画布稀疏行哈希 1ms 精准重定位测试
    {
        constexpr int W10 = 420;
        constexpr int H10 = 360;
        constexpr int TOTAL10_H = 3800; // >10 屏

        std::vector<uint32_t> doc10(static_cast<size_t>(W10) * TOTAL10_H, 0xFFFFFFFFu);
        for (int y = 0; y < TOTAL10_H; ++y) {
            int line = y / 18, inL = y % 18;
            if (inL >= 3 && inL < 14) {
                uint32_t s = static_cast<uint32_t>(line * 2246822519u + inL * 53u + 7u);
                int rLim = W10 - 30 - static_cast<int>((line * 61) % 150);
                for (int x = 20 + static_cast<int>((line * 13) % 30); x < rLim; ++x) {
                    s = s * 1664525u + 1013904223u;
                    if (((s >> 23) & 3u) != 0) doc10[static_cast<size_t>(y) * W10 + x] = 0xFF111827u;
                }
            }
        }

        ScrollStitcher st10;
        if (!st10.init(W10, H10)) return 140;
        const int maxOff10 = TOTAL10_H - H10;
        for (int off = 0; ; off += 120) {
            int curOff = std::min(off, maxOff10);
            st10.feedFrame(doc10.data() + static_cast<size_t>(curOff) * W10);
            if (curOff == maxOff10) break;
        }
        if (st10.rows() != TOTAL10_H) return 141;

        // 模拟用户从最底部（off=3440）一口气猛甩回到第 2 屏（off=420，相距 3020px 远超 ±2h=720px）
        st10.feedFrame(doc10.data() + static_cast<size_t>(420) * W10);
        if (st10.isLost()) return 142;
        if (std::abs(st10.pos() - 420) > 1) return 143;
    }

    // 用例 11（单框“左不动右动”防重复测试）：模拟左 260px 静止聊天栏（含气泡文字、底部图标条与竖向分割线）+ 右侧 580px 滚动正文
    {
        constexpr int W11 = 840;
        constexpr int H11 = 280;
        constexpr int SIDE_L = 260;
        constexpr int TOTAL11_H = 1200;

        // 构造左侧静止聊天栏（纯白底 + 深灰“我觉得应该方案2”圆角气泡 + 底部图标条 + 右边缘 x=259 浅灰竖线）
        std::vector<uint32_t> leftPanel(static_cast<size_t>(SIDE_L) * H11, 0xFFFFFFFFu);
        for (int y = 0; y < H11; ++y) {
            leftPanel[static_cast<size_t>(y) * SIDE_L + (SIDE_L - 1)] = 0xFFE2E8F0u; // 竖向分割线
        }
        // 中部聊天气泡（y ∈ [60, 120), x ∈ [36, 210)）
        for (int y = 60; y < 120; ++y) {
            for (int x = 36; x < 210; ++x) {
                bool edge = (y < 62 || y >= 118 || x < 38 || x >= 208);
                bool glyph = (y >= 80 && y < 100 && x >= 56 && x < 190 && ((x + y * 3) % 5 < 2));
                if (edge) leftPanel[static_cast<size_t>(y) * SIDE_L + x] = 0xFFCBD5E1u;
                else if (glyph) leftPanel[static_cast<size_t>(y) * SIDE_L + x] = 0xFF1E293Bu;
            }
        }
        // 底部复制/点赞图标条（y ∈ [230, 250), x ∈ [40, 200)）
        for (int y = 230; y < 250; ++y) {
            for (int x = 40; x < 200; ++x) {
                if ((x % 28) < 12) {
                    leftPanel[static_cast<size_t>(y) * SIDE_L + x] = 0xFF475569u;
                }
            }
        }

        // 构造右侧滚动正文（白底丰富不重复深色文字行）
        const int rightW = W11 - SIDE_L;
        std::vector<uint32_t> rightDoc(static_cast<size_t>(rightW) * TOTAL11_H, 0xFFFFFFFFu);
        for (int y = 0; y < TOTAL11_H; ++y) {
            int line = y / 22, inL = y % 22;
            if (inL >= 4 && inL < 16) {
                uint32_t s = static_cast<uint32_t>(line * 2654435761u + inL * 97u + 31u);
                int rLim = rightW - 24 - static_cast<int>((line * 59) % 180);
                for (int x = 24; x < rLim; ++x) {
                    s = s * 1664525u + 1013904223u;
                    if (((s >> 24) & 3u) != 0 && ((x + line * 5) % 8 != 0)) {
                        uint8_t sh = static_cast<uint8_t>(24 + ((s >> 16) & 0x3F));
                        rightDoc[static_cast<size_t>(y) * rightW + x] =
                            0xFF000000u | (uint32_t(sh) << 16) | (uint32_t(sh) << 8) | sh;
                    }
                }
            }
        }

        ScrollStitcher st11;
        if (!st11.init(W11, H11)) return 150;
        std::vector<uint32_t> f11(static_cast<size_t>(W11) * H11);
        const int maxOff11 = TOTAL11_H - H11;
        for (int off = 0; ; off += 80) {
            int curOff = std::min(off, maxOff11);
            for (int y = 0; y < H11; ++y) {
                uint32_t* dstRow = f11.data() + static_cast<size_t>(y) * W11;
                std::memcpy(dstRow, leftPanel.data() + static_cast<size_t>(y) * SIDE_L,
                            static_cast<size_t>(SIDE_L) * 4);
                std::memcpy(dstRow + SIDE_L, rightDoc.data() + static_cast<size_t>(curOff + y) * rightW,
                            static_cast<size_t>(rightW) * 4);
            }
            st11.feedFrame(f11.data());
            if (curOff == maxOff11) break;
        }
        st11.finish();
        if (st11.rows() != TOTAL11_H) return 151;
        if (st11.fixedLeft() < SIDE_L - 8 || st11.fixedLeft() > SIDE_L + 4) return 152;

        ImageBuffer out11 = st11.snapshotImage();
        const auto* px11 = reinterpret_cast<const uint32_t*>(out11.pixels.data());
        // 1) 首屏 [0, H11) 左侧气泡与底部图标完整保留（与 leftPanel 像素一致）
        for (int y = 0; y < H11; ++y) {
            if (std::memcmp(px11 + static_cast<size_t>(y) * W11,
                            leftPanel.data() + static_cast<size_t>(y) * SIDE_L,
                            static_cast<size_t>(SIDE_L - 8) * 4) != 0) {
                return 153;
            }
        }
        // 2) 延伸区 [H11, TOTAL11_H) 左侧必须彻底零气泡/零图标重复（全为纯白背景 + x=fixedLeft-1 浅灰竖线）
        for (int y = H11; y < TOTAL11_H; ++y) {
            const uint32_t* row = px11 + static_cast<size_t>(y) * W11;
            for (int x = 0; x < st11.fixedLeft() - 2; ++x) {
                if (row[x] != 0xFFFFFFFFu) return 154;
            }
        }
        // 3) 右侧滚动正文区域 100% 精确拼接
        for (int y = 0; y < TOTAL11_H; ++y) {
            if (std::memcmp(px11 + static_cast<size_t>(y) * W11 + SIDE_L + 4,
                            rightDoc.data() + static_cast<size_t>(y) * rightW + 4,
                            static_cast<size_t>(rightW - 4) * 4) != 0) {
                return 155;
            }
        }
    }

    // 用例 12（单框“左动右不动”防重复测试）：模拟左侧 520px 滚动列表 + 右侧 280px 深色静止详情面板
    {
        constexpr int W12 = 800;
        constexpr int H12 = 280;
        constexpr int LEFT_W = 520;
        constexpr int SIDE_R = W12 - LEFT_W;
        constexpr int TOTAL12_H = 1100;
        constexpr uint32_t kDarkBg = 0xFF1E293Bu;

        std::vector<uint32_t> leftDoc(static_cast<size_t>(LEFT_W) * TOTAL12_H, 0xFFF8FAFCu);
        for (int y = 0; y < TOTAL12_H; ++y) {
            int line = y / 20, inL = y % 20;
            if (inL >= 4 && inL < 15) {
                uint32_t s = static_cast<uint32_t>(line * 2246822519u + inL * 73u + 17u);
                int rLim = LEFT_W - 24 - static_cast<int>((line * 43) % 140);
                for (int x = 20; x < rLim; ++x) {
                    s = s * 1664525u + 1013904223u;
                    if (((s >> 23) & 3u) != 0) leftDoc[static_cast<size_t>(y) * LEFT_W + x] = 0xFF0F172Au;
                }
            }
        }

        std::vector<uint32_t> rightPanel(static_cast<size_t>(SIDE_R) * H12, kDarkBg);
        for (int y = 0; y < H12; ++y) {
            rightPanel[static_cast<size_t>(y) * SIDE_R + 0] = 0xFF475569u; // 左侧竖向分割线
        }
        for (int y = 50; y < 180; ++y) {
            if ((y % 24) >= 6 && (y % 24) < 16) {
                for (int x = 28; x < SIDE_R - 28; ++x) {
                    if (((x + y) % 4) != 0) rightPanel[static_cast<size_t>(y) * SIDE_R + x] = 0xFFE2E8F0u;
                }
            }
        }

        ScrollStitcher st12;
        if (!st12.init(W12, H12)) return 160;
        std::vector<uint32_t> f12(static_cast<size_t>(W12) * H12);
        const int maxOff12 = TOTAL12_H - H12;
        for (int off = 0; ; off += 84) {
            int curOff = std::min(off, maxOff12);
            for (int y = 0; y < H12; ++y) {
                uint32_t* dstRow = f12.data() + static_cast<size_t>(y) * W12;
                std::memcpy(dstRow, leftDoc.data() + static_cast<size_t>(curOff + y) * LEFT_W,
                            static_cast<size_t>(LEFT_W) * 4);
                std::memcpy(dstRow + LEFT_W, rightPanel.data() + static_cast<size_t>(y) * SIDE_R,
                            static_cast<size_t>(SIDE_R) * 4);
            }
            st12.feedFrame(f12.data());
            if (curOff == maxOff12) break;
        }
        st12.finish();
        if (st12.rows() != TOTAL12_H) return 161;
        if (st12.fixedRight() < SIDE_R - 8 || st12.fixedRight() > SIDE_R + 4) return 162;

        ImageBuffer out12 = st12.snapshotImage();
        const auto* px12 = reinterpret_cast<const uint32_t*>(out12.pixels.data());
        // 延伸区 [H12, TOTAL12_H) 右侧必须为纯净深色底 kDarkBg（零亮色文字重复）
        const int rxStart = W12 - st12.fixedRight() + 2;
        for (int y = H12; y < TOTAL12_H; ++y) {
            const uint32_t* row = px12 + static_cast<size_t>(y) * W12;
            for (int x = rxStart; x < W12; ++x) {
                if (row[x] != kDarkBg) return 163;
            }
        }
        // 左侧滚动列表区 100% 精确拼接
        for (int y = 0; y < TOTAL12_H; ++y) {
            if (std::memcmp(px12 + static_cast<size_t>(y) * W12,
                            leftDoc.data() + static_cast<size_t>(y) * LEFT_W,
                            static_cast<size_t>(LEFT_W - 4) * 4) != 0) {
                return 164;
            }
        }
    }

    return 0;
}

} // namespace yg
