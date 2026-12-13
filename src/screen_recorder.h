#pragma once
#include "common.h"
#include "settings.h"
#include "video_timeline.h"
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

namespace yg {

struct MediaDeviceInfo {
    std::wstring id;
    std::wstring name;
};

struct RecordConfig {
    RECT captureRect{};      // 屏幕物理坐标录制区
    HWND targetWindow = nullptr; // 窗口跟随目标 HWND（可空）
    bool windowFollow = false;   // true = 启用 WGC 单窗口纯净捕获（遮挡不入镜+拖动跟随）
    int resolutionMode = 0;  // 0=原始尺寸, 1=1080p, 2=720p
    int fps = 30;            // 30 / 60 / 120
    int encoderMode = 0;     // 0=H.264(硬件), 1=H.264(软件)
    int quality = 80;        // 10..100
    int captureApi = 0;      // 0=DXGI(推荐), 1=WGC, 2=GDI
    int gifResolution = 0;   // 0=原始尺寸, 1=720p, 2=480p
    int gifFps = 10;         // 10 / 15 / 20
    bool exportAsGif = false;
    bool enableSysAudio = true;
    bool enableMicAudio = true;
    std::wstring sysDeviceId;
    std::wstring micDeviceId;
    HotkeySpec zoomMarkHotkey = defaultZoomMarkHotkey(); // 录制中快捷打点运镜热键
    std::function<void()> onZoomMarked;                  // 打点回调（触发 UI 轻提示）
    std::function<void(const std::wstring&)> onWgcFallback; // WGC 失败回退回调
    // 若开启摄像头，提供最新摄像头帧，由录屏内核写入独立轻量临时流（不烧死进桌面帧）
    std::function<bool(std::vector<uint8_t>&, int&, int&)> camFrameProvider;
};

struct RecordedSessionResult {
    bool ok = false;
    std::wstring error;
    std::wstring tempMp4Path;
    std::wstring tempCamMp4Path; // 独立摄像头画中画临时流（为空表示未录摄像头）
    bool camStreamFailed = false; // 开启了摄像头但独立流编码失败（剪辑窗需明确告知用户）
    int width = 0;
    int height = 0;
    int fps = 30;
    int64_t durationMs = 0;
    bool exportAsGif = false;
    std::vector<CursorSample> cursorSamples;
    std::vector<KeystrokeEvent> keyEvents;
    std::vector<ZoomMarkEvent> zoomMarks;
    // 录制期间零开销均匀预采样的胶片缩略图（96x54，最多 32 张 < 660KB），进入剪辑界面 0ms 秒出
    std::vector<ImageBuffer> previewThumbs;
};

// 枚举本机活动系统输出设备（扬声器/耳机）、麦克风与摄像头设备（按需延迟加载 WASAPI / MF）
std::vector<MediaDeviceInfo> enumerateCameraDevices();

// 摄像头画中画浮窗（支持矩形 / 圆形 / 方形三种风格，可拖拽移动与滚轮调大小，正常入镜）
class CameraPreviewWindow {
public:
    struct SharedState;

    CameraPreviewWindow() = default;
    ~CameraPreviewWindow() { close(); }

    bool open(HINSTANCE hInst, const std::wstring& deviceId, int styleMode, RECT anchorRect, bool mirror = true);
    void setStyle(int styleMode);
    void setMirror(bool mirror);
    void setDevice(const std::wstring& deviceId);
    void setExcludeFromCapture(bool exclude);
    bool copyLatestFrameBgra(std::vector<uint8_t>& outBgra, int& outW, int& outH) const;
    void close();
    bool isOpen() const { return hwnd_ != nullptr; }

private:
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void applyWindowShape();
    static void workerLoop(std::shared_ptr<SharedState> state, std::wstring deviceId);

    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    int styleMode_ = 0; // 0=矩形, 1=圆形, 2=方形
    bool mirror_ = true;
    int winW_ = 220;
    int winH_ = 165;
    std::wstring deviceId_;
    std::shared_ptr<SharedState> state_;
    std::thread worker_;
};

// 独立屏幕录制内核（独立线程 + 独立 DXGI/GDI 采集 + WASAPI 系统声/麦克风混音 + MF H.264 编码 + 光标遥测）
class ScreenRecorder {
public:
    ScreenRecorder() = default;
    ~ScreenRecorder() { abort(); }

    ScreenRecorder(const ScreenRecorder&) = delete;
    ScreenRecorder& operator=(const ScreenRecorder&) = delete;

    bool start(const RecordConfig& cfg);
    void setPaused(bool paused);
    bool isPaused() const { return paused_.load(); }
    bool isRecording() const { return recording_.load(); }
    std::wstring lastError() const;

    // 低级输入钩子（光标点击遥测 + 运镜打点热键）。
    // WH_MOUSE_LL / WH_KEYBOARD_LL 的回调只会投递到「安装它的那条线程」的消息队列里执行，
    // 而且系统会阻塞输入直到回调返回。所以这里起一条专属钩子线程（自建消息泵、ABOVE_NORMAL），
    // UI 线程只做一次「启动」，与输入延迟和界面绘制彻底解耦。
    // 绝对不能把钩子装在随手就退出的后台工作线程上：那会让每次鼠标/键盘事件都等到
    // LowLevelHooksTimeout（默认 300ms）才放行，表现就是整机鼠标键盘僵死。
    void attachInputHooks();   // 任意线程可调用（幂等，内部起钩子线程）
    void detachInputHooks();   // 任意线程可调用（幂等，停线程并解钩）
    bool inputHooksActive() const { return mouseHook_ != nullptr && keyHook_ != nullptr; }

    // 录制期间实时切换系统声/麦克风静音状态
    void setSysAudioEnabled(bool enabled) { sysAudioOn_.store(enabled); }
    void setMicAudioEnabled(bool enabled) { micAudioOn_.store(enabled); }

    // 当前有效录制时长（毫秒，已扣除暂停时间）与实时捕获区域（WGC 窗口跟随时同步移动）
    int64_t elapsedMs() const;
    // 高精度录制时长（100ns，QPC 直算，供写帧 PTS 用；避免整毫秒量化造成 120fps 下 8/9ms 交替）
    int64_t elapsed100ns() const;
    RECT currentCaptureRect() const;

    // 麦克风实时电平峰值（0.0~1.0，供工具条麦克风图标做电平动效；静音/暂停/未开麦时为 0）
    float micLevel() const { return micLevel_.load(); }

    // 正常停止录制并收尾 MP4 文件，返回录制结果（供自动打开剪辑界面）
    RecordedSessionResult stop();

    // 取消录制并删除临时文件
    void abort();

    // 录制中在设置里改了快捷键要立刻生效（钩子线程按原子快照读，不留数据竞争）
    void setZoomMarkHotkey(const HotkeySpec& hk);
    HotkeySpec zoomMarkHotkey() const;

    // CLI 自测：光标遥测采样密度、点击完整性、越界对齐与上限抽稀闸门
    static int runCursorTelemetryTest();

private:
    static LRESULT CALLBACK cursorHookProc(int nCode, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK keyHookProc(int nCode, WPARAM wp, LPARAM lp);
    static void hookThreadMain(ScreenRecorder* self);
    void recordThreadMain();
    void audioCaptureLoop(bool isLoopback, std::wstring deviceId);
    void pushCursorEvent(POINT screenPt, CursorEventType ev);
    void pushKeyEvent(DWORD vkCode);
    void pushZoomMarkNow();

    RecordConfig cfg_{};
    std::wstring tempMp4Path_;
    std::wstring tempCamMp4Path_;
    int outW_ = 0;
    int outH_ = 0;

    std::atomic<bool> recording_{ false };
    std::atomic<bool> stopRequested_{ false };
    std::atomic<bool> paused_{ false };
    std::atomic<bool> sysAudioOn_{ true };
    std::atomic<bool> micAudioOn_{ true };
    std::atomic<bool> recordOk_{ false };
    std::atomic<bool> camStreamOk_{ false };
    std::atomic<float> micLevel_{ 0.0f };

    mutable std::mutex liveRectMu_;
    RECT liveCaptureRect_{};

    mutable std::mutex errMu_;
    std::wstring lastError_;

    // start() 同步等待编码器真实就绪握手（绝不再假报成功）
    std::mutex startMu_;
    std::condition_variable startCv_;
    int startState_ = 0; // 0=初始化中, 1=已就绪, -1=失败

    // 高精度时钟（扣除暂停）
    LARGE_INTEGER qpcFreq_{};
    std::atomic<int64_t> startQpc_{ 0 };
    std::atomic<int64_t> pauseStartQpc_{ 0 };
    std::atomic<int64_t> pausedAccumQpc_{ 0 };
    std::atomic<int64_t> finalDurationMs_{ 0 };

    // 音频环形队列（统一 48kHz 立体声 float32，带无爆音平滑淡入淡出）
    struct AudioRing {
        std::mutex mu;
        std::vector<float> fifo;
        float lastL = 0.0f;
        float lastR = 0.0f;
        bool wasDry = true;
        void push(const float* samples, size_t floats);
        void popSmooth(float* dst, size_t floats);
        void clear();
    };
    AudioRing sysRing_;
    AudioRing micRing_;

    // 光标遥测、按键 OSD、运镜打点与预采样胶片缩略图
    HHOOK mouseHook_ = nullptr;
    HHOOK keyHook_ = nullptr;
    std::thread hookThread_;                 // 专属低级钩子线程（自建消息泵，见 attachInputHooks）
    std::atomic<DWORD> hookThreadId_{ 0 };
    std::atomic<bool> zoomMarkKeyHeld_{ false };  // 钩子线程写、UI 线程巡检读：必须原子
    UINT hotkeyDownMods_ = 0;                     // 钩子自己维护的修饰键状态（钩子线程独占）
    std::atomic<uint64_t> hkZoomMarkPacked_{ 0 }; // mods<<32 | vk：UI 写、钩子线程读
    std::mutex cursorMu_;
    std::vector<CursorSample> cursorSamples_;
    ULONGLONG lastLeftClickTick_ = 0;
    std::mutex keyMu_;
    std::vector<KeystrokeEvent> keyEvents_;
    DWORD lastKeyVk_ = 0;
    ULONGLONG lastKeyTick_ = 0;
    std::mutex markMu_;
    std::vector<ZoomMarkEvent> zoomMarks_;
    std::mutex thumbMu_;
    std::vector<ImageBuffer> previewThumbs_;

    std::thread videoThread_;
    std::thread sysAudioThread_;
    std::thread micAudioThread_;
};

} // namespace yg
