#pragma once
#include "common.h"

namespace yg {

// 工业级双阶段长截图拼接内核（抗平滑滚动 / 抗悬浮按钮 / 抗底部渐变遮罩 / 固定顶底栏自动识别）：
// 阶段 1：灰度抽样 + 变化像素掩码 + 剔除最差 10% 异常行，精准估计帧间滚动位移；
// 阶段 2：基于已拼画布多屏上下文做落点唯一性仲裁，并采用“深度覆盖式追加”用中上部清晰区域
//         自动洗净此前留在底部的悬浮按钮（如 ↓）与半透明渐变遮罩，避免重影与发灰。
class ScrollStitcher {
public:
    ScrollStitcher() = default;
    ~ScrollStitcher() { reset(); }

    ScrollStitcher(const ScrollStitcher&) = delete;
    ScrollStitcher& operator=(const ScrollStitcher&) = delete;

    bool init(int width, int height);
    void reset();

    // 喂入一帧自顶向下 32bpp BGRA 画面（宽 width、高 height），返回画布是否发生变化
    // expectedDeltaPos 可选：由滚轮-像素 EMA 标定给出的期望画布坐标变化量（>0 向下滚，<0 向上滚，0 表示未知）
    bool feedFrame(const uint32_t* bgraTopDown, int expectedDeltaPos = 0);

    // 停稳后用当前清晰静止帧刷新画布尾部，消除快速滚动运动模糊
    bool refreshTail(const uint32_t* bgraTopDown);

    // 结束前将最后一帧底部暂扣的固定底栏补齐到画布末尾
    void finish();

    // 拷贝当前拼接结果为 ImageBuffer
    ImageBuffer snapshotImage() const;

    int width() const { return w_; }
    int frameHeight() const { return h_; }
    int rows() const { return canvasH_; }
    int pos() const { return pos_; }
    int maxRows() const { return maxRows_; }
    int fixedLeft() const { return fixedLeft_; }
    int fixedRight() const { return fixedRight_; }
    bool isFirst() const { return first_; }
    bool isLost() const { return lost_; }
    bool isFull() const { return full_; }
    int dirtyFromRow() const { return dirtyFromRow_; }
    void clearDirtyRow() { dirtyFromRow_ = canvasH_; }
    const uint32_t* canvasData() const {
        return canvas_.empty() ? nullptr : reinterpret_cast<const uint32_t*>(canvas_.data());
    }

    // 允许 OCR/保存取消前临时补齐底栏后回滚 rows
    void truncateRows(int targetRows) {
        if (targetRows >= 0 && targetRows < canvasH_) {
            canvasH_ = targetRows;
            canvas_.resize(static_cast<size_t>(canvasH_) * rowBytes_);
            canvasLum_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(cols_));
            canvasFeat_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(cols_));
            canvasRowHash_.resize(static_cast<size_t>(canvasH_));
            canvasStatic_.resize(static_cast<size_t>(canvasH_) * static_cast<size_t>(maskCols_));
            full_ = (canvasH_ >= maxRows_);
            if (fixedBottom_ > 0) bottomBarTrimmed_ = true;
            dirtyFromRow_ = std::min(dirtyFromRow_, canvasH_);
        }
    }

private:
    static constexpr int kBands = 8;

    struct FrameProfile {
        int w = 0;
        int h = 0;
        int cols = 0;
        int colStepX = 1;
        std::vector<uint8_t> lum;    // cols * h 抽样亮度
        std::vector<uint8_t> feat;   // cols * h（1 = 前景文字/图标/边缘特征点）
        std::vector<uint8_t> rowHasFeat; // h 该行是否包含足够前景特征
        std::vector<int> rowChanged; // h 每行与上一帧变化点数
        std::vector<uint64_t> bandHash;  // h * kBands（横向 8 条带 6-bit 量化 FNV-1a 哈希，0=无纹理）
        std::vector<uint64_t> rowHash;   // h 全行有效列 6-bit 量化 FNV-1a 哈希（用于全画布 1ms 长距重定位）
        bool isBlank = false;            // 整帧有效列是否为纯色空白页
        int blankTopRun = 0;             // 顶部连续纯色空白行数
        int blankBottomRun = 0;          // 底部连续纯色空白行数
        uint8_t blankLumTop = 255;       // 顶部空白亮度
        uint8_t blankLumBot = 255;       // 底部空白亮度
        uint32_t blankColorBgra = 0xFFFFFFFFu; // 纯色空白帧背景色

        int sampleX(int c) const {
            return std::min(w - 1, c * colStepX + colStepX / 2);
        }
        void build(const uint8_t* bgra, int width, int height);
        bool sameAs(const FrameProfile& o) const;
        void markChanged(const FrameProfile& prev);
    };

    struct Step {
        int shift = 0;          // 内容位移：负数 = 内容上移（页面向下滚）
        int staticTop = 0;
        int staticBottom = 0;
        bool topIsBar = false;
        bool bottomIsBar = false;
        bool confident = false;
    };

    struct Placed {
        bool ok = false;
        int top = 0;
    };

    static constexpr int kMaxRows = 32000;
    static constexpr size_t kMaxBytes = 160ull << 20; // ~160MB 安全上限

    int contentTop() const { return fixedTop_; }
    int contentBottom() const { return std::max(fixedTop_ + 8, h_ - fixedBottom_); }
    int activePixelX0() const { return fixedLeft_; }
    int activePixelX1() const { return std::max(fixedLeft_ + 1, w_ - fixedRight_); }
    void effectiveColRange(int cols, int colStepX, int& c0, int& c1) const;

    static int identicalEdgeRun(const FrameProfile& prev, const FrameProfile& cur,
                                bool fromBottom, int c0, int c1);
    static bool edgeIsBar(const FrameProfile& cur, int run, bool fromBottom, int c0, int c1);
    static int refineFixedEdge(const FrameProfile& cur, int run, bool fromBottom, int c0, int c1);

    Step matchStep(const FrameProfile& prev, const FrameProfile& cur,
                   int hint, bool haveHint) const;
    int canvasBadAt(const FrameProfile& cur, int frameTop, int rowStep, int colStep) const;
    Placed scanAround(const FrameProfile& cur, int predicted, int win) const;
    Placed relocalizeFullCanvas(const FrameProfile& cur) const;
    bool tryBridgeBlank(const uint8_t* frame, FrameProfile& cur, int expectedDeltaPos);
    void syncCanvasCache(int dstStart, int srcStart, int rows, const FrameProfile& cur);
    void detectStaticSideBars(const uint8_t* frame, int shift);
    void sampleSideFillStyle(int x0, int x1, bool edgeOnRight, uint32_t& outFill, uint32_t& outEdge) const;
    void fillStaticSideRow(int dy);
    void sanitizeCanvasSideBars();
    void detectStaticOverlay(const uint8_t* frame, int shift, int prevPos);
    void cleanStaticCellsInCanvas(const uint8_t* frame, const FrameProfile& cur);
    void growDown(const uint8_t* frame, const FrameProfile& cur);
    void growUp(const uint8_t* frame, const FrameProfile& cur);
    void updateBands(const Step& s);
    void setBaseline(FrameProfile&& cur, const uint8_t* frame);

    int w_ = 0;
    int h_ = 0;
    int cols_ = 0;
    int maskCols_ = 0;
    size_t rowBytes_ = 0;
    int maxRows_ = 0;

    bool first_ = true;
    bool lost_ = false;
    bool full_ = false;
    bool tailRefreshed_ = false;
    bool bottomBarTrimmed_ = false;

    std::vector<uint8_t> canvas_;
    std::vector<uint8_t> canvasLum_;    // canvasH_ * cols_（高速缓存对齐查找表）
    std::vector<uint8_t> canvasFeat_;   // canvasH_ * cols_
    std::vector<uint64_t> canvasRowHash_; // canvasH_（每行 8 字节，支持 1ms 全画布长距重定位）
    std::vector<uint8_t> canvasStatic_; // canvasH_ * maskCols_（1 = 该 8px 格曾被静态悬浮物遮挡，待纯净帧洗净）
    std::vector<uint8_t> frameStatic_;  // h_ * maskCols_（当前帧检测到的屏幕固定悬浮物掩码）
    std::vector<uint8_t> staticRaw_;    // 复用临时缓冲
    int canvasH_ = 0;
    int pos_ = 0;
    int predicted_ = 0;
    int dirtyFromRow_ = 0;
    // 跨整屏空白桥接状态（离开空白前暂不分配伪空白行，避免底部反复滚轮拉出假白边）
    bool inBlankBridge_ = false;
    int blankBridgeTravel_ = 0;
    uint32_t blankBridgeColor_ = 0xFFFFFFFFu;

    FrameProfile prev_;
    std::vector<uint8_t> prevPixels_;
    std::vector<uint8_t> initFramePixels_; // 首帧副本：锁定静止侧栏时保留纯净首屏 [0, h_)
    mutable std::vector<uint16_t> badScratch_; // 复用截尾均值缓冲，零循环堆分配

    int fixedTop_ = 0;
    int fixedBottom_ = 0;
    int candTop_ = 0;
    int candBottom_ = 0;
    int topHits_ = 0;
    int bottomHits_ = 0;
    int topMiss_ = 0;
    int bottomMiss_ = 0;

    // 左右静止侧栏自动隔离（解决单框“一边不动一边动”时静止侧栏被重复平铺的问题，下方纯色延展）
    int fixedLeft_ = 0;
    int fixedRight_ = 0;
    int candLeft_ = 0;
    int candRight_ = 0;
    int leftHits_ = 0;
    int rightHits_ = 0;
    int leftMiss_ = 0;
    int rightMiss_ = 0;
    uint32_t leftFillColor_ = 0xFFFFFFFFu;
    uint32_t rightFillColor_ = 0xFFFFFFFFu;
    uint32_t leftEdgeColor_ = 0;
    uint32_t rightEdgeColor_ = 0;

    int lastShift_ = 0;
    bool haveShift_ = false;
    int lostMotion_ = 0;
};

struct ScrollCallbacks {
    std::function<void(const ImageBuffer& img, POINT screenPos)> onPin;
    std::function<void(const ImageBuffer& img, const std::wstring& note)> onRecordHistory;
    std::function<void(const wchar_t* title, const wchar_t* body)> onNotify;
    std::function<void()> onClosed;
};

// 滚动长截图交互会话：镂空高亮框 + 右侧缩略图预览条 + 底部控制条（支持手动/自动滚动）
class ScrollCaptureSession {
public:
    ~ScrollCaptureSession() { cancel(); }

    bool start(HINSTANCE hInst, HWND ownerMsgHwnd, RECT screenRect, ScrollCallbacks cb);
    void cancel();
    bool isActive() const { return active_; }

private:
    enum ButtonId {
        BtAuto = 0,
        BtOcr,
        BtPin,
        BtSave,
        BtCancel,
        BtOk,
        BtCount
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK wheelHookProc(int nCode, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    HWND createAuxWindow(DWORD exStyle, int x, int y, int w, int h);
    void setHotkeys(bool enable);
    void installWheelHook(bool enable);
    bool grabFrame();
    void updateThumb();
    void onTick();
    void onAutoScrollTick();
    void stopAutoScroll();
    void drawBar(HDC dc);
    void drawView(HDC dc);
    RECT buttonRect(int idx) const;
    int hitButton(POINT pt) const;
    void handleButton(int idx);
    void triggerOcrOnLong();
    int px(float v) const { return static_cast<int>(std::lround(v * dpi_)); }

    HINSTANCE hInst_ = nullptr;
    HWND ownerMsgHwnd_ = nullptr;
    ScrollCallbacks cb_;
    bool active_ = false;
    bool autoScroll_ = false;
    bool ocrBusy_ = false;
    bool readingOcr_ = false;
    uint32_t ocrSeq_ = 0;

    // 自动滚动背压流控 + 双重触底确认 + 失配有限回退预算
    int autoStepsSinceFrame_ = 0;
    int autoStationaryDelta_ = 0;
    ULONGLONG autoStationarySinceMs_ = 0;
    ULONGLONG lastAutoTickMs_ = 0;
    int autoSignedWheelSent_ = 0;
    int autoRecoverRounds_ = 0;
    int autoRecoverStepsInRound_ = 0;
    int autoRecoverBaseRows_ = 0;
    bool autoRecovering_ = false;

    // 低级鼠标滚轮钩子 + 滚轮-像素 EMA 自适应标定（供跨空白桥接与期望位移提示）
    HHOOK wheelHook_ = nullptr;
    int pendingWheelDelta_ = 0;
    double pxPerWheelDelta_ = 0.0;
    bool pxPerWheelCalibrated_ = false;

    RECT screenRc_{};
    float dpi_ = 1.0f;
    HWND frameHwnd_ = nullptr;
    HWND viewHwnd_ = nullptr;
    HWND barHwnd_ = nullptr;
    int barW_ = 0;
    int barH_ = 0;
    int hoverBtn_ = -1;
    int downBtn_ = -1;
    int quietTicks_ = 0;

    HDC shotDc_ = nullptr;
    HBITMAP shotBmp_ = nullptr;
    HGDIOBJ shotOldBmp_ = nullptr;
    uint32_t* shotBits_ = nullptr;

    ScrollStitcher stitcher_;

    // 右侧缩略图预览缓冲
    std::vector<uint32_t> thumb_;
    int tw_ = 0;
    int trows_ = 0;
    int tcap_ = 0;
};

// CLI 算法自测入口（`YGShot.exe --scroll-test`）
int runScrollSelfTestCli();

} // namespace yg
