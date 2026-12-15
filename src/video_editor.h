#pragma once
#include "common.h"
#include "settings.h"
#include "screen_recorder.h"
#include "recorder_ui.h"
#include "video_timeline.h"
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace yg {

struct VideoEditorCallbacks {
    std::function<void(const wchar_t* title, const wchar_t* body)> onNotify;
    std::function<void()> onClosed;
};

// 深色极简视频剪辑窗口（参考 FoxRec 非线性贝塞尔运镜 + Recordly 时间轴架构）：
// 1) 后台 Latest-Wins 异步 Scrubbing 解码线程 + GPU 硬件源矩形 60fps 零卡顿实时运镜预览
// 2) 录屏预采样缩略图 0ms 秒出，仅视频预览轨允许点击/拖动移动时间轴，源时间驱动可顺滑停在删减段内预览
// 3) 移除额外音频剪辑轨，保留原片音频修剪/变速导出；底栏按钮整齐排布并直接嵌入运镜控制胶囊
// 4) 暂停选中运镜块时显示可视化紫色 4 角可拖「放大选区框」（支持手动焦点定位与倍率滑块双向联动）
// 5) 运镜轨/变速轨严格非重叠、禁止双击添加（仅按钮添加，双击已有块改属性）
// 6) 无剪辑零重编码秒保存（<20ms）+ 原子临时文件写入 + 未导出关闭防丢片保护
class VideoEditorWindow {
public:
    VideoEditorWindow();
    ~VideoEditorWindow();

    bool open(HINSTANCE hInst, HWND ownerMsgHwnd, RecordedSessionResult recorded,
              const AppSettings& settings, VideoEditorCallbacks cb);
    // 双击 .ygproj：解析项目规格并还原剪辑态后打开剪辑器（源片为稳定副本，关闭时不删除）
    bool openProject(const std::wstring& projectPath, HINSTANCE hInst, HWND ownerMsgHwnd,
                     const AppSettings& settings, VideoEditorCallbacks cb);

    struct HeadlessExportResult {
        bool ok = false;
        bool cancelled = false;
        int segments = 1;
        std::wstring error;
    };
    // CLI 复测：不开窗直接跑与 UI 完全相同的 exportWorker 导出链路
    HeadlessExportResult exportHeadless(VideoEditProject snap, AppSettings settingsSnap,
                                       std::wstring dstPath, bool asGif);
    void close();
    bool isOpen() const { return hwnd_ != nullptr; }

private:
    enum TrackKind {
        TrackNone = 0,
        TrackCut,
        TrackZoom,
        TrackSpeed,
    };

    enum DragOp {
        DragNone = 0,
        DragPlayhead,
        DragTrimLeft,
        DragTrimRight,
        DragBlockMove,
        DragBlockLeft,
        DragBlockRight,
        DragCropBox,
        DragZoomBoxCorner,
        DragZoomBoxMove,
        DragZoomScaleSlider,
        DragSpeedSlider,
        DragFollowSmoothSlider,
        DragMotionBlurSlider,
        DragCamSizeSlider,
        DragTimelineScroll,
        DragTimelinePan,
    };

    struct EditSnapshot {
        int64_t trimStartMs = 0;
        int64_t trimEndMs = 0;
        std::vector<TimeRange> cutRanges;
        CropRectNorm crop;
        std::vector<ZoomRegion> zooms;
        std::vector<SpeedRegion> speeds;
        bool showClickRipples = false;
        bool showKeyOsd = false;
        CamOverlayConfig camOverlay;
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool initDecoder();
    void releaseDecoder();
    void requestDecodeAsync(int64_t targetSrcMs);
    void scrubWorkerLoop();
    void buildFilmstripAsync();
    void rebuildTimeline();
    void seekSourceMs(int64_t srcMs);
    void stepPlayback();
    void togglePlay();
    void addZoomAtPlayhead();
    void applyAutoZoomSuggestions();
    void addSpeedAtPlayhead(float speed);
    void addCutAtPlayhead();
    void deleteSelectedItem();
    void persistZoomPrefs();
    void persistOverlayPrefs();
    EditSnapshot captureSnapshot() const;
    bool snapshotsEqual(const EditSnapshot& a, const EditSnapshot& b) const;
    void applySnapshot(const EditSnapshot& s, bool persist = true);
    void pushUndoSnapshot();
    void undoEdit();
    void redoEdit();
    void showToast(const std::wstring& msg, ULONGLONG durationMs = 2400);
    void updateHoverTooltip(POINT clientPt);
    void startPreviewAudio();
    void stopPreviewAudio();
    void audioPlayLoop(std::wstring mp4Path);

    void startExport(bool pickSavePath, bool copyToClipboard);
    void exportWorker(VideoEditProject snap, AppSettings settingsSnap, std::wstring dstPath, bool asGif, bool copyToClipboard);

    void computeLayout();
    void render();
    void drawPreview(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);
    void drawTimeline(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);
    void drawZoomControlStrip(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);
    void drawSpeedControlStrip(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);
    void drawZoomSettingsPopover(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);
    void drawOverlayPopover(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);
    void drawBottomBar(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);
    void drawExportProgress(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);
    void drawClosePrompt(ID2D1HwndRenderTarget* rt, ID2D1SolidColorBrush* br);

    // 关闭剪辑工作台：有导出中/未保存时先出深色自绘确认卡片（skipExportPrompt=true 表示已确认过取消导出，跳过第一层）
    void requestClose(bool skipExportPrompt = false);
    void confirmCloseChoice(int btnIndex);

    int64_t xToSourceMs(float x) const;
    float sourceMsToX(int64_t ms) const;
    double maxTimelineZoom() const;
    double visibleTimelineDurationMs() const;
    void clampTimelineView();
    void zoomTimelineAt(float clientX, double factor);
    void panTimelineByMs(double deltaMs);
    void resetTimelineView();
    void ensurePlayheadVisible();
    void finishActiveDrag(bool releaseCapture);
    D2D1_RECT_F currentTimelineScrollThumbRect() const;
    D2D1_RECT_F currentVideoFitRect() const;
    bool isZoomBoxEditVisible() const;
    D2D1_RECT_F currentZoomBoxScreenRect(const D2D1_RECT_F& fit) const;
    int hitCropHandle(POINT pt, const D2D1_RECT_F& fit) const;
    int hitZoomBoxHandle(POINT pt, const D2D1_RECT_F& fit) const; // 0..3=TL/TR/BR/BL角, 4=框内, -1=未命中
    LPCWSTR resolveCursorAt(POINT pt) const;

    HINSTANCE hInst_ = nullptr;
    HWND ownerMsgHwnd_ = nullptr;
    HWND hwnd_ = nullptr;
    float dpi_ = 1.0f;
    AppSettings settings_;
    VideoEditorCallbacks cb_;

    VideoEditProject proj_;
    std::vector<TimelineSegment> segs_;
    int64_t outDurationMs_ = 0;
    int64_t playSrcMs_ = 0; // 主播放头源视频时间坐标 [0, sourceDurationMs]，允许自由停在删减段内查看
    int64_t lastDecodedReqSrcMs_ = -1;
    bool playing_ = false;
    ULONGLONG lastPlayTickMs_ = 0;

    // 交互状态
    bool cropMode_ = false;
    bool zoomPopoverOpen_ = false;
    bool overlayPopoverOpen_ = false;
    bool hasExported_ = false;
    TrackKind selTrack_ = TrackNone;
    int selIdx_ = -1;
    DragOp dragOp_ = DragNone;
    int cropDragHandle_ = -1;
    int zoomBoxDragHandle_ = -1;
    POINT dragStartPt_{};
    int64_t dragOrigStartMs_ = 0;
    int64_t dragOrigEndMs_ = 0;
    CropRectNorm dragOrigCrop_{};
    CameraViewRect dragOrigZoomBox_{};
    float dragOrigZoomScale_ = 1.8f;
    int hoverBtn_ = -1;
    int hoverZoomCtrl_ = -1; // 0=Follow, 1=Gear
    int hoverCurveBtn_ = -1; // 0=Cubic, 1=Quintic, 2=Spring
    double timelineZoom_ = 1.0;        // 时间轴缩放倍率 [1.0, maxTimelineZoom()]
    double timelineViewStartMs_ = 0.0; // 当前视口左边界源时间（毫秒）
    double dragOrigViewStartMs_ = 0.0;
    bool hoverTimelineReset_ = false;
    bool hoverTimelineScroll_ = false;
    ModernTooltip tooltip_;

    // 撤销/重做栈（上限 50 步，支持 Ctrl+Z / Ctrl+Y）
    std::vector<EditSnapshot> undoStack_;
    std::vector<EditSnapshot> redoStack_;
    EditSnapshot dragBeforeSnap_{};
    bool hasDragSnap_ = false;

    // 后台异步 Scrubbing 解码线程（主视频 + 独立摄像头画中画流）
    std::mutex frameMu_;
    std::shared_ptr<const std::vector<uint8_t>> curFrameBgra_;
    uint64_t frameVer_ = 0;
    uint64_t uploadedFrameVer_ = 0;
    std::shared_ptr<const std::vector<uint8_t>> curCamBgra_;
    int curCamW_ = 0;
    int curCamH_ = 0;
    uint64_t camFrameVer_ = 0;
    uint64_t uploadedCamVer_ = 0;

    std::mutex scrubMu_;
    std::condition_variable scrubCv_;
    bool scrubStop_ = false;
    bool scrubHasReq_ = false;
    int64_t scrubReqMs_ = 0;
    std::thread scrubThread_;

    std::mutex stripMu_;
    std::vector<ImageBuffer> filmstrip_;
    std::atomic<bool> stripCancel_{ false };
    std::thread stripThread_;

    // 剪辑器内置 WASAPI 实时有声预览播放器（按需流式解码，无时长截断、恒定极低内存）
    std::atomic<bool> audioPlayStop_{ false };
    std::atomic<int64_t> audioSyncSrcMs_{ 0 };
    std::atomic<float> audioPlaySpeed_{ 1.0f };
    std::atomic<bool> audioSeekDirty_{ false };
    std::thread audioPlayThread_;

    // D2D 渲染资源（srcBmp_ 为主视频 GPU 纹理，camBmp_ 为独立摄像头 GPU 纹理）
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<ID2D1StrokeStyle> roundStroke_;
    ComPtr<ID2D1Bitmap> srcBmp_;
    int srcBmpW_ = 0;
    int srcBmpH_ = 0;
    ComPtr<ID2D1Bitmap> camBmp_;
    int camBmpW_ = 0;
    int camBmpH_ = 0;
    std::vector<ComPtr<ID2D1Bitmap>> stripBmps_;
    bool stripBmpsDirty_ = false;
    ComPtr<IDWriteTextFormat> fmtUi_;
    ComPtr<IDWriteTextFormat> fmtSmall_;
    ComPtr<IDWriteTextFormat> fmtBody_; // 多行正文（自动换行、不省略），供关闭确认卡片使用

    // 布局缓存（3 轨：预览缩略图 + 运镜 + 变速）
    D2D1_RECT_F rcPreviewArea_{};
    D2D1_RECT_F rcTrackArea_{};
    D2D1_RECT_F rcThumbLane_{};
    D2D1_RECT_F rcZoomLane_{};
    D2D1_RECT_F rcSpeedLane_{};
    D2D1_RECT_F rcTimelineNav_{};
    D2D1_RECT_F rcTimelineScrollTrack_{};
    D2D1_RECT_F rcTimelineResetBtn_{};
    D2D1_RECT_F rcBottomBar_{};

    // 嵌入底栏中段的运镜控制胶囊 & 变速控制胶囊（单选对应块时同位展示）
    D2D1_RECT_F rcZoomStrip_{};
    D2D1_RECT_F rcZoomScaleTrack_{};
    D2D1_RECT_F rcZoomFollowBtn_{};
    D2D1_RECT_F rcZoomGearBtn_{};
    D2D1_RECT_F rcSpeedStrip_{};
    D2D1_RECT_F rcSpeedSliderTrack_{};
    D2D1_RECT_F rcZoomPopover_{};
    D2D1_RECT_F rcPopCurveBtns_[3]{};
    D2D1_RECT_F rcPopSmoothToggle_{};
    D2D1_RECT_F rcPopFollowTrack_{};
    D2D1_RECT_F rcPopBlurTrack_{};

    // 底栏「叠加」弹出深色设置卡片（点击波纹 / 按键提示 / 独立摄像头 8 方位吸附+镜像+大小）
    D2D1_RECT_F rcOverlayPopover_{};
    D2D1_RECT_F rcOvRippleToggle_{};
    D2D1_RECT_F rcOvKeyOsdToggle_{};
    D2D1_RECT_F rcOvCamShowToggle_{};
    D2D1_RECT_F rcOvCamMirrorToggle_{};
    D2D1_RECT_F rcOvCamAvoidToggle_{};
    D2D1_RECT_F rcOvCamPosBtns_[8]{};
    D2D1_RECT_F rcOvCamSizeTrack_{};

    enum BotBtn {
        BbPlay = 0,
        BbOverlay,
        BbCut,
        BbCrop,
        BbSpeed,
        BbAutoZoom,
        BbAddZoom,
        BbOpenDir,
        BbSaveAs,
        BbExport,
        BbCopyFile,
        BbCount
    };
    D2D1_RECT_F rcBotBtns_[BbCount]{};

    // 后台导出状态
    std::atomic<bool> exporting_{ false };
    std::atomic<bool> exportCancel_{ false };
    std::atomic<int> exportPct_{ 0 };
    std::thread exportThread_;
    std::function<void(bool, bool, const std::wstring&, int)> headlessSink_; // 仅无窗口 CLI 路径使用
    std::wstring toastText_;
    ULONGLONG toastUntil_ = 0;

    // 导出进度浮层（悬浮卡片：进度条 + 取消按钮，导出中窗口不再"假死"，随时可取消回剪辑界面）
    bool exportIsGif_ = false;      // 当前导出是 GIF 还是 MP4（决定卡片标题文案）
    bool hoverExportCancel_ = false;
    D2D1_RECT_F rcExportCard_{};
    D2D1_RECT_F rcExportCancel_{};

    // 关闭确认弹层（自绘深色卡片，视觉与所有编辑器弹层统一；替代系统 MessageBox）
    enum ClosePromptKind { CpNone = 0, CpExporting = 1, CpUnsaved = 2 };
    int closePrompt_ = CpNone;
    int hoverCloseBtn_ = -1;
    D2D1_RECT_F rcCloseCard_{};
    D2D1_RECT_F rcCloseBtn_[3]{};
};

} // namespace yg
