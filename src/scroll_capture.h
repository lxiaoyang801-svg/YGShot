#pragma once
#include "common.h"
#include "wgc_monitor_capture.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <thread>

namespace yg {

// 长截图拼接内核：按 snow-shot (snow-stitch-images) 的决策逻辑复刻。
//
// 五条核心机制：
//  1) 三态 MotionOutcome：Motion{offset} / NoMotion / Indeterminate；判不准时画布一个像素不动，
//     且合成参考帧保持不变，下一帧仍与同一参考比对（累积位移不丢，不漏段）。
//  2) 全局位移估计：分块均衡的局部特征 + 双向 mutual 匹配 + Lowe ratio + 分块 inlier 投票 +
//     残差增益 + 置信度。固定吸附块只投 offset=0 的少数票，自动成为 outlier，无需识别它。
//  3) 合成参考帧 synthetic_reference + ReferenceMode{Synthetic, CanvasWindow}。
//  4) 只追加当前帧尾部 band（band_height + tail_matches_rows 校验 + truncate_end 回退重绘），
//     而不是整帧覆盖；顶部横幅 / 中部吸附块因此天然不会被重复复制。
//  5) 视口状态机 ViewportState{position, maxPosition} + transition → Append/Prepend/Contained。
class ScrollStitcher {
public:
    ScrollStitcher() = default;
    ~ScrollStitcher() { reset(); }

    ScrollStitcher(const ScrollStitcher&) = delete;
    ScrollStitcher& operator=(const ScrollStitcher&) = delete;

    bool init(int width, int height);
    void reset();

    // 喂入一帧自顶向下 32bpp BGRA 画面，返回画布是否发生变化。
    // 位移完全由图像估计，不使用滚轮 hint。scrolling 仅表示「用户此刻仍在滚动」，
    // 用于判定「画布不再增长却还在滚」= 真漏拼（见 feedFrame 内 stuckSinceMs_）。
    bool feedFrame(const uint32_t* bgraTopDown, bool scrolling = false);

    // 停稳后用清晰静止帧刷新画布尾部（消除快速滚动运动模糊）
    bool refreshTail(const uint32_t* bgraTopDown);

    // 结束前把最后一帧尚未追加的尾部补齐
    void finish();

    // 拷贝当前拼接结果为 ImageBuffer
    ImageBuffer snapshotImage() const;

    int width() const { return w_; }
    int frameHeight() const { return h_; }
    int rows() const { return canvasH_; }
    int pos() const { return static_cast<int>(statePos_); }
    int maxRows() const { return maxRows_; }
    int fixedLeft() const { return 0; }
    int fixedRight() const { return 0; }
    bool isFirst() const { return first_; }
    bool isLost() const { return lost_; }
    // 粘滞失配：一旦漏拼即置位，只在真正重新拼上后清除（用于"一直提示到回滚到位"）
    bool isSyncLost() const { return syncLost_; }
    bool isFull() const { return full_; }
    int dirtyFromRow() const { return dirtyFromRow_; }
    void clearDirtyRow() { dirtyFromRow_ = canvasH_; }
    const uint32_t* canvasData() const {
        return canvas_.empty() ? nullptr : reinterpret_cast<const uint32_t*>(canvas_.data());
    }

    // 允许 OCR/保存取消前临时补齐尾部后回滚 rows
    void truncateRows(int targetRows) {
        if (targetRows >= 0 && targetRows < canvasH_) {
            canvasH_ = targetRows;
            canvas_.resize(static_cast<size_t>(canvasH_) * rowBytes_);
            maxPosition_ = std::max<int64_t>(0, static_cast<int64_t>(canvasH_) - h_);
            statePos_ = std::min(statePos_, maxPosition_);
            full_ = (canvasH_ >= maxRows_);
            dirtyFromRow_ = std::min(dirtyFromRow_, canvasH_);
        }
    }

private:
    // ---- 三态决策 ----
    enum class Outcome { Motion, NoMotion, Indeterminate };
    struct Estimate {
        Outcome outcome = Outcome::Indeterminate;
        int offset = 0;
        float confidence = 0.0f;
        float directSimilarity = 0.0f;
    };
    enum class RefMode { Synthetic, CanvasWindow };
    enum class Branch { Append, Prepend, Contained, Skip, NoMovement };

    struct ViewportState { int64_t position = 0; int64_t maxPosition = 0; };
    struct Transition {
        ViewportState next;
        Branch branch = Branch::NoMovement;
        int growth = 0;
    };

    // ---- 分块布局 / 局部特征 ----
    static constexpr int kTileSize = 32;
    static constexpr int kMaxFeatures = 2500;
    static constexpr int kMaxFeaturesPerTile = 8;
    static constexpr int kMaxCandidates = 8;
    static constexpr int kInlierTolerance = 2;
    static constexpr int kMaxCrossAxisDelta = 4;
    static constexpr int kMinInlierMatches = 8;
    static constexpr int kMinInlierTiles = 4;

    struct Feature {
        int x = 0;
        int y = 0;
        int resp = 0;
        uint64_t desc[4] = { 0, 0, 0, 0 };  // 256-bit BRIEF，与 Rust [u8;32] 容量一致
        int tile = 0;
    };
    struct Observation {
        float distance = 0.0f;
        int refTile = 0;
        int refX = 0, refY = 0;
        int incX = 0, incY = 0;
        int dx = 0;
        int dy = 0;
    };
    struct TileSim {
        float value = 0.0f;
        float texture = 0.0f;
        bool valid = false;
    };
    struct SimMap {
        std::vector<TileSim> tiles;
        int cols = 0;
        int rows = 0;
        float mean() const;
        float atTile(int tile) const;
        float atPoint(int x, int y) const;
        float textureAt(int tile) const;
    };
    // 1/4 降采样亮度图 + 水平梯度（对应 snow-shot 的 GrayImage）
    struct GrayDown {
        int w = 0, h = 0;
        std::vector<float> lum;
        std::vector<float> grad;
    };
    static GrayDown makeGrayDown(const uint8_t* bgra, int w, int h);
    struct Candidate {
        int offset = 0;
        float score = 0.0f;
        float weightedInlierShare = 0.0f;
        float spatialCoverage = 0.0f;
        float residualGain = 0.0f;
        float alignmentError = 0.0f;
        int rawInliers = 0;
        int inlierTiles = 0;
    };

    // ---- 估计 ----
    int tileIndex(int x, int y) const;
    int extractFeatures(const uint8_t* bgra, Feature* out, int maxOut) const;
    std::vector<Observation> mutualObservations(const Feature* ref, int nRef,
                                                 const Feature* inc, int nInc) const;
    SimMap buildSimMap(const GrayDown& reference, const GrayDown& incoming, int offset) const;
    std::vector<int> candidateOffsets(const std::vector<Observation>& obs, int maximumShift) const;
    Candidate scoreCandidate(int offset, const std::vector<Observation>& obs,
                             const SimMap& direct, const SimMap& zero,
                             const SimMap& compensated) const;
    Estimate estimateMotion(const uint8_t* reference, const uint8_t* previousRaw,
                            const uint8_t* incoming);

    // ---- 像素注册通道（1:1 对照 snow-shot registration.rs / search.rs / full_overlap.rs）----
    // 与 ORB 特征通道平行、每帧都跑：它的 Verified 结论可以直接采纳，
    // 不受 raw_inliers / inlier_tiles 门槛约束；Ambiguous 则整帧拒绝。
    static constexpr int kRegColumns       = 64;   // PROPOSAL_COLUMNS
    static constexpr int kRegLanes         = 8;    // LANES
    static constexpr int kRegVerifyColumns = 128;  // VERIFICATION_COLUMNS
    static constexpr int kRegVerifyRows    = 256;  // VERIFICATION_ROWS
    static constexpr int kRegMinBands      = kRegLanes / 2;

    struct RegView {
        const uint8_t* pixels = nullptr;
        int width = 0;
        int height = 0;
        int columns = 0;                 // 提案用的横向抽样列数（= min(64, width)）
        std::vector<uint8_t> samples;    // height * columns * 3（BGR，原生像素抽样）
    };
    struct RegResidual {
        uint32_t aligned = 0;
        uint32_t change = 0;
    };
    struct RegOverlap {
        std::vector<std::array<RegResidual, kRegLanes>> rows;
        float loss = 1.0f;
        float lowerLoss = 1.0f;
        uint64_t absolute = 0;
        uint64_t worstRow = 0;
        float preference(const RegOverlap& other) const;
        float separatePreference(const RegOverlap& other) const;
        float compare(const RegOverlap& other, float threshold) const;
    };
    struct RegFit {
        RegOverlap overlap;
        float error = 1.0f;
        int blocks = 0;
        int supportedBands = 0;
        bool dominant = false;
    };
    struct RegOffsetFit {
        int offset = 0;
        int16_t bias[3] = {0, 0, 0};
        RegFit proposal;
        bool gradientReady = false;
        RegFit gradient;
        bool fullReady = false;
        RegOverlap full;
        bool verifyReady = false;
        float verifyConfidence = 0.0f;
        float verifyError = 1.0f;
        int verifyBlocks = 0;
        bool verified = false;
    };
    enum class RegState { Unavailable, Ambiguous, Verified };
    struct RegResult {
        RegState state = RegState::Unavailable;
        int offset = 0;
        float confidence = 0.0f;
        float error = 1.0f;
        int blocks = 0;
        std::vector<int> aliases;
    };

    void buildRegView(const uint8_t* bgra, RegView& v) const;
    void regNative(const RegView& v, int y, int x, int16_t out[3]) const;
    void regSample(const RegView& v, int y, int idx, int16_t out[3]) const;
    void regSignal(const RegView& v, int y, int x, bool native, bool gradient,
                   int16_t out[3]) const;
    uint64_t regSignature(const RegView& v, int y, int colBegin, int colEnd) const;
    std::vector<int> regPixelProposals(const RegView& a, const RegView& b, int limit) const;
    void regExposure(const RegView& a, const RegView& b, int d, int16_t bias[3]) const;
    RegFit regFit(const RegView& ref, const RegView& raw, const RegView& inc, int d,
                  const int16_t bias[3], bool gradient, bool native) const;
    RegOverlap regFullOverlap(const RegView& ref, const RegView& raw, const RegView& inc, int d,
                              const int16_t bias[3]) const;
    bool regRepeatsAt(const RegView& v, int shift) const;
    static uint32_t regDistance(const int16_t a[3], const int16_t b[3], const int16_t bias[3],
                                bool gradient);
    std::vector<int> regCandidateShifts(const std::vector<int>& pixels,
                                        const std::vector<int>& features, int limit) const;
    float regCompare(RegOffsetFit& a, RegOffsetFit& b, const RegView& ref, const RegView& raw,
                     const RegView& inc, float threshold) const;
    RegResult regRegister(const RegView& ref, const RegView& raw, const RegView& inc,
                          const std::vector<int>& features, int limit, float threshold,
                          std::vector<int>* outTested = nullptr);
    // 像素级 ±2 精修（对照 estimator.rs refine_motion_offset）
    int refineMotionOffset(const uint8_t* reference, const uint8_t* incoming, int strongest,
                           int maximumShift, const std::vector<Observation>& obs,
                           float* precisionError) const;
    mutable int regFullComparisons_ = 0;   // 本帧执行 full_overlap 的次数（诊断用）

    // ---- 状态机与写入 ----
    static int bandHeight(int viewportHeight, int shift);
    Transition transitionOf(int offset) const;
    void prepareComparisonReference();
    bool visiblePixelsEqual(const uint8_t* a, const uint8_t* b) const;
    bool identicalInterior(const uint8_t* reference, const uint8_t* incoming) const;
    bool tailMatchesRows(const uint8_t* frame, int start, int end) const;
    void truncateEnd(int newExtent);
    void truncateStart(int span);
    void appendBand(const uint8_t* frame, int start, int end);
    void prependBand(const uint8_t* frame, int start, int end);
    static void synthesizeAppend(std::vector<uint8_t>& ref, const uint8_t* incoming,
                                 int w, int h, int shift);
    static void synthesizePrepend(std::vector<uint8_t>& ref, const uint8_t* incoming,
                                  int w, int h, int shift);

    static constexpr int kMaxRows = 32000;
    static constexpr size_t kMaxBytes = 160ull << 20;
    static constexpr uint64_t kStuckMs = 500;    // 用户持续滚动却画布一直不增长满这么久就提示

    int w_ = 0;
    int h_ = 0;
    int maskCols_ = 0;              // 仅用于 reset 兼容，无实际用途
    size_t rowBytes_ = 0;
    int maxRows_ = 0;
    int canvasH_ = 0;
    int tileCols_ = 0;
    int tileRows_ = 0;

    bool first_ = true;
    bool lost_ = false;
    bool syncLost_ = false;
    bool full_ = false;
    bool tailRefreshed_ = false;
    int dirtyFromRow_ = 0;
    int sceneCutStreak_ = 0;
    int noMotionStreak_ = 0;
    int indeterminateStreak_ = 0;   // 有运动但估不出位移的连续次数（手动快滚漏拼的可见化依据）
    uint64_t stuckSinceMs_ = 0;     // 「用户还在滚、画布却一直不增长」的起点时刻；0 表示未计时

    std::vector<uint8_t> canvas_;        // canvasH_ * rowBytes_
    std::vector<uint8_t> previousRaw_;    // h_ * rowBytes_（上一帧原始）
    std::vector<uint8_t> syntheticRef_;  // h_ * rowBytes_（合成参考帧）
    RefMode refMode_ = RefMode::Synthetic;
    int64_t loadedWindow_ = -1;           // 已载入 syntheticRef_ 的画布窗口 position
    int64_t statePos_ = 0;
    int64_t maxPosition_ = 0;

    // 参考帧特征缓存：合成参考帧未变化时可复用
    std::vector<Feature> cachedRefFeatures_;
    bool refFeaturesValid_ = false;

    // 分块特征复用缓冲
    mutable std::vector<Feature> featA_;
    mutable std::vector<Feature> featB_;
    mutable std::vector<Observation> obsScratch_;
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
    void updateHoverPreview();
    void endHover();
    int thumbVisibleFrom(int shown) const;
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

    // ---- 拼接工作线程 ----
    // feedFrame 单帧约 29ms，同步跑在 UI 线程会让每个 tick 都超出 16ms 节拍。
    // 这里把拼接整体挪到独立线程，UI 线程只投帧（约 1ms）并读取状态快照。
    struct StitchView {
        int w = 0, fh = 0, rows = 0, pos = 0;
        bool first = true, lost = false, syncLost = false, full = false;
        uint64_t seq = 0;
        int wheelDelta = 0;
    };
    bool startStitcher();
    void stopStitcher();
    bool pauseStitcher();
    void resumeStitcher();
    void postFrame(bool tailRefresh);
    void stitchLoop();
    void refreshViewLocked();
    StitchView viewState() const;
    bool stitchBehind() const;
    bool frameQueueFull() const;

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
    // 最近一次真实滚轮事件的时刻（GetTickCount64）。pendingWheelDelta_ 会被静止逻辑清零，
    // 不能用来判断「用户是否还在滚」，故单独记一个永不清零的时间戳。
    uint64_t lastWheelMs_ = 0;
    static constexpr uint64_t kScrollActiveMs = 250;
    double pxPerWheelDelta_ = 0.0;
    bool pxPerWheelCalibrated_ = false;

    RECT screenRc_{};
    float dpi_ = 1.0f;
    HWND frameHwnd_ = nullptr;
    HWND viewHwnd_ = nullptr;
    HWND barHwnd_ = nullptr;
    HWND previewHwnd_ = nullptr;
    int barW_ = 0;
    int barH_ = 0;
    int hoverBtn_ = -1;
    int downBtn_ = -1;
    int quietTicks_ = 0;

    HDC shotDc_ = nullptr;
    HBITMAP shotBmp_ = nullptr;
    HGDIOBJ shotOldBmp_ = nullptr;
    uint32_t* shotBits_ = nullptr;

    std::unique_ptr<WgcMonitorCapturer> wgcMonitor_;
    bool wdaExclusionOk_ = true;
    bool wgcPausedForHover_ = false;

    ScrollStitcher stitcher_;

    // 拼接线程（stitchAsync_ 为 false 时退回 UI 线程同步拼接）
    // 有界采帧队列（按 48MB 字节预算夹取 [2, 6] 帧）：吸收短时抖动、保留中间踏脚石帧，
    // 静止帧去重不占槽，满队时背压停抓（既保帧间连续性又避免过载空耗拷贝带宽）。
    struct QueuedFrame {
        std::vector<uint8_t> pixels;
        bool refreshTail = false;
        bool scrolling = false;
        int wheelDelta = 0;
        uint64_t seq = 0;
    };
    static constexpr size_t kMaxFrameQueue = 6;
    static constexpr size_t kMaxQueueBytes = 48ull << 20;
    std::thread stitchThread_;
    mutable std::mutex stitchMx_;
    std::condition_variable stitchCv_;
    std::deque<QueuedFrame> frameQueue_;
    std::vector<std::vector<uint8_t>> freeFrames_;
    size_t frameBytes_ = 0;
    size_t maxQueueDepth_ = kMaxFrameQueue;
    bool stitchBusy_ = false;
    bool stitchPaused_ = false;
    bool stitchStop_ = false;
    bool stitchAsync_ = false;
    uint64_t submitSeq_ = 0;
    uint64_t doneSeq_ = 0;
    std::atomic<bool> wheelWakePosted_{ false };
    StitchView sv_;
    // UI 侧上次消费到的结果，用于把异步结果对齐到原来的同步决策流程
    uint64_t consumedSeq_ = 0;
    int seenRows_ = 0;
    int seenPos_ = 0;
    bool seenLost_ = false;
    bool seenSyncLost_ = false;
    bool seenFull_ = false;
    bool seenFirst_ = true;
    double lastStitchMs_ = 0.0;          // 工作线程实测的单帧拼接/缩略图耗时
    double lastThumbMs_ = 0.0;

    // 实时缩略图预览缓冲 + hover 原分辨率大图预览
    std::vector<uint32_t> thumb_;
    int tw_ = 0;
    int trows_ = 0;
    int tcap_ = 0;
    std::vector<uint32_t> hoverPixels_;
    bool hoverActive_ = false;
    int hoverSourceTop_ = -1;
};

// CLI 算法自测入口（`YGShot.exe --scroll-test`）
int runScrollSelfTestCli();

} // namespace yg
