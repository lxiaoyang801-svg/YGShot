#pragma once
#include "common.h"
#include "settings.h"
#include "screen_recorder.h"
#include "capture.h"
#include <atomic>
#include <thread>

namespace yg {

// 现代 Direct2D 抗锯齿圆角自绘弹出菜单（浅色/深色主题匹配，彻底替代系统复古直角 TrackPopupMenu）
// screenPt 为屏幕坐标锚点；alignAbove=true 时在锚点上方弹出（如底栏按钮），否则在下方弹出
int showModernPopupMenu(HWND owner, POINT screenPt, const std::vector<std::wstring>& items,
                        int curIdx, float dpi, bool darkTheme, int minWidthPx = 0, bool alignAbove = false,
                        bool excludeFromCapture = false);

// 共享 Direct2D 深色圆角悬浮提示气泡（供录屏工具条、剪辑窗口复用，零重复造轮子）
class ModernTooltip {
public:
    ~ModernTooltip() { hide(); destroy(); }

    void show(HINSTANCE hInst, POINT anchorScreenPt, const std::wstring& text, float dpi, bool preferAbove = true,
              bool excludeFromCapture = false);
    void hide();
    void destroy();

private:
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void render();

    HWND hwnd_ = nullptr;
    std::wstring text_;
    float dpi_ = 1.0f;
    int width_ = 0;
    int height_ = 0;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<IDWriteTextFormat> fmt_;
};

// 共享界面内深色圆角提示胶囊（复刻截图顶部 Toast，替代生硬的 Windows 系统气泡通知）
class FloatingToast {
public:
    ~FloatingToast() { close(); }

    void show(HINSTANCE hInst, POINT centerAnchorScreenPt, const std::wstring& text, float dpi,
              UINT durationMs = 2200, const RECT* avoidRect = nullptr, bool excludeFromCapture = false);
    void hide();
    void close();

private:
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void render();

    HWND hwnd_ = nullptr;
    std::wstring text_;
    float dpi_ = 1.0f;
    int width_ = 0;
    int height_ = 0;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<IDWriteTextFormat> fmt_;
};

struct RecorderSessionCallbacks {
    // 录制正常结束并生成临时 MP4 后回调（主线程调用，用于自动打开 6 功能剪辑界面）
    std::function<void(RecordedSessionResult result)> onFinished;
    // 录制偏好变更时同步写回 AppSettings
    std::function<void(const AppSettings& s)> onSettingsChanged;
    std::function<void(const wchar_t* title, const wchar_t* body)> onNotify;
    std::function<void()> onClosed;
};

// 屏幕录制交互会话：
// 1) 启动后复刻截图（不启用智能选区）的稳重框选：冻结桌面快照 + 顶层窗口吸附（兜底当前显示器全屏）+ 自由拖拉框选
// 2) 确认区域后弹出 8 蓝点微调边框 + 深色 Direct2D 抗锯齿极简工具条（带悬浮 Tooltip 与界面内 Toast）+ 深色屏幕录制设置弹窗
// 3) 仅录制期间对蓝框（始终）与工具条/设置窗/悬停提示（按「显示工具条」开关）开启 WDA_EXCLUDEFROMCAPTURE，平时允许自由截图
class RecorderSession {
public:
    ~RecorderSession() { close(); }

    bool open(HINSTANCE hInst, HWND ownerMsgHwnd, const AppSettings& settings, RecorderSessionCallbacks cb);
    void toggleStartStop();
    void close(bool preserveIfRecording = false);
    bool isOpen() const { return open_; }
    bool isRecording() const { return recorder_.isRecording(); }

private:
    enum ToolBtn {
        TbDrag = 0,
        TbRecStop,
        TbPause,
        TbTimer,
        TbFormat,
        TbBarCapture,
        TbWindowFollow,
        TbSysAudio,
        TbMicAudio,
        TbCamera,
        TbSettings,
        TbClose,
        TbCount
    };

    static LRESULT CALLBACK selectWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK frameWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK barWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK settingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK preRecEscHookProc(int nCode, WPARAM wp, LPARAM lp);

    void installPreRecEscHook();
    void removePreRecEscHook();

    LRESULT handleSelectMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleFrameMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleBarMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleSettingsMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool beginAreaSelection();
    void closeAreaSelection();
    void finishAreaSelection(RECT screenRect, HWND targetHwnd = nullptr);
    void updateSelectHover(POINT localPt);
    void cycleSelectHoverLevel(int step);
    void drawSelectionD2D();

    void updateFrameGeometry(bool recordingMode);
    void positionBarBelowFrame();
    void drawFrameD2D();
    void releaseFrameRenderResources();
    void drawBarD2D();
    void drawSettingsDialog();
    void openSettingsDialog();
    void closeSettingsDialog();
    void persistSettings();
    void syncCameraPreview();
    void startRecording();
    void onStartFinished(bool ok);
    void stopRecordingAndFinish();
    void pickSaveFolder();
    void showBarToast(const std::wstring& msg);
    void updateBarTooltip(int btnIdx);

    D2D1_RECT_F barButtonRectF(int idx) const;
    int hitBarButton(POINT pt) const;
    int hitFrameHandle(POINT clientPt) const;
    int px(float v) const { return static_cast<int>(std::lround(v * dpi_)); }

    HINSTANCE hInst_ = nullptr;
    HWND ownerMsgHwnd_ = nullptr;
    AppSettings settings_;
    RecorderSessionCallbacks cb_;
    bool open_ = false;
    float dpi_ = 1.0f;

    // 阶段 0：复刻截图（不启用智能选区）稳重框选层（顶层窗口吸附 + 显示器全屏兜底 + 自由框选）
    HWND selectHwnd_ = nullptr;
    RECT virtualBounds_{};
    ImageBuffer selBgImg_;
    std::vector<WindowCandidate> selTopWindows_;
    RECT selHoverRect_{};
    HWND selHoverHwnd_ = nullptr;
    bool selHasHover_ = false;
    // 录前框选层级链：命中窗口 → 当前显示器 → 整个虚拟桌面（滚轮 / Tab 逐级切换，到头即停）
    std::vector<RECT> selHoverChain_;
    int selHoverIdx_ = 0;
    HWND selHoverLockWin_ = nullptr;
    bool selHoverManual_ = false;
    POINT selMousePt_{};
    bool selDragging_ = false;
    bool selMovedEnough_ = false;
    POINT selStartPt_{};
    RECT selCurRect_{};
    ComPtr<ID2D1HwndRenderTarget> selRt_;
    ComPtr<ID2D1Bitmap> selBgBmp_;
    ComPtr<ID2D1SolidColorBrush> selBrush_;
    ComPtr<IDWriteTextFormat> fmtSelHint_;

    // 阶段 1：选区蓝框窗口（录前 8 蓝点可微调，开录后变为 2px 纯穿透不入镜细框；缓存 DC/DIB/DCRenderTarget/Brush 零高频分配）
    HWND frameHwnd_ = nullptr;
    HDC frameMemDc_ = nullptr;
    HBITMAP frameDib_ = nullptr;
    HGDIOBJ frameOldBmp_ = nullptr;
    void* frameDibBits_ = nullptr;
    int frameDibW_ = 0;
    int frameDibH_ = 0;
    ComPtr<ID2D1DCRenderTarget> frameDcRt_;
    ComPtr<ID2D1SolidColorBrush> frameBrush_;
    RECT recRc_{};
    HWND targetHwnd_ = nullptr;
    bool windowFollowOn_ = false;
    int framePad_ = 8;
    int dragHandle_ = -1;
    POINT dragStartPt_{};
    RECT dragStartRc_{};

    // 阶段 1：深色 Direct2D 抗锯齿极简悬浮工具条窗口
    HWND barHwnd_ = nullptr;
    ComPtr<ID2D1HwndRenderTarget> barRt_;
    ComPtr<ID2D1StrokeStyle> roundStroke_;
    ComPtr<IDWriteTextFormat> fmtBarText_;
    int barW_ = 0;
    int barH_ = 0;
    int hoverBtn_ = -1;
    int downBtn_ = -1;
    bool barDragging_ = false;
    POINT barDragOff_{};
    bool barMovedManually_ = false;
    int64_t lastBarSec_ = -1;
    int64_t lastBlinkPhase_ = -1;   // 录制红点闪烁相位（0.5 秒翻转一次）
    ULONGLONG recClickTick_ = 0;    // 点「开始录制」的时刻（启动期间秒表也从这里起算）
    ModernTooltip tooltip_;
    FloatingToast toast_;

    // 深色屏幕录制设置弹窗（Direct2D SetDpi(96,96)，全软件统一深炭黑风格）
    HWND setHwnd_ = nullptr;
    ComPtr<ID2D1HwndRenderTarget> setRt_;
    ComPtr<IDWriteTextFormat> fmtTitle_;
    ComPtr<IDWriteTextFormat> fmtLabel_;
    ComPtr<IDWriteTextFormat> fmtVal_;
    std::vector<MediaDeviceInfo> camDevices_;
    bool draggingQuality_ = false;
    bool recordingZoomMarkHk_ = false;
    int  hkConflictKind_ = 0;      // 运镜打点热键冲突体检结果：0 无 / 1 软件内重复 / 2 被其他程序占用（仅设置页展示）
    int  hkReservedClass_ = 0;    // 0 无 / 1 通用常用键（橙） / 2 系统保留（红，被拒绝后持续显示）
    int hoverSetCtrl_ = -1;
    D2D1_RECT_F rcSetClose_{};
    D2D1_RECT_F rcSetRes_{};
    D2D1_RECT_F rcSetFps_{};
    D2D1_RECT_F rcSetEnc_{};
    D2D1_RECT_F rcSetQualTrack_{};
    D2D1_RECT_F rcSetApi_{};
    D2D1_RECT_F rcSetZoomMarkHk_{};
    D2D1_RECT_F rcSetGifRes_{};
    D2D1_RECT_F rcSetGifFps_{};
    D2D1_RECT_F rcSetCam_{};
    D2D1_RECT_F rcSetCamStyle_[3]{};
    D2D1_RECT_F rcSetCamMirror_{};
    D2D1_RECT_F rcSetChangeDir_{};
    D2D1_RECT_F rcSetOpenDir_{};

    ScreenRecorder recorder_;
    CameraPreviewWindow cameraWin_;
    HHOOK preRecEscHook_ = nullptr;

    // 后台启动录制：编码器初始化（DXGI/MF/硬编探测）可能要数百毫秒，绝不阻塞工具条 UI 线程
    std::thread startThread_;
    std::atomic<bool> starting_{ false };
    std::atomic<int> startResult_{ 0 }; // 0=启动中, 1=成功, -1=失败
};

} // namespace yg
