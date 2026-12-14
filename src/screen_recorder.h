#pragma once
#include "common.h"
#include "settings.h"
#include "video_timeline.h"
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace yg {

// 大像素缓冲独立占虚拟内存区：>=1MB 用 VirtualAlloc，释放时 VirtualFree(MEM_RELEASE)
// 立刻把页还给系统。走 CRT 堆（malloc/vector）时 free 后页仍留在进程工作集里，
// 任务管理器看不到回落。小缓冲仍走 malloc，不为一次性小块付系统调用。
// 参考 snow-shot snow_memory/pixel_buffer.h。
class PixelBuf {
public:
    PixelBuf() = default;
    explicit PixelBuf(size_t bytes) { reset(bytes); }
    ~PixelBuf() { release(); }
    PixelBuf(const PixelBuf&) = delete;
    PixelBuf& operator=(const PixelBuf&) = delete;
    PixelBuf(PixelBuf&& o) noexcept : p_(o.p_), n_(o.n_), mapped_(o.mapped_) {
        o.p_ = nullptr; o.n_ = 0; o.mapped_ = false;
    }
    PixelBuf& operator=(PixelBuf&& o) noexcept {
        if (this != &o) {
            release();
            p_ = o.p_; n_ = o.n_; mapped_ = o.mapped_;
            o.p_ = nullptr; o.n_ = 0; o.mapped_ = false;
        }
        return *this;
    }
    // 失败时保持空（size()==0），调用方必须检查，绝不回退到堆上凑合分配。
    void reset(size_t bytes) {
        release();
        if (bytes == 0) return;
        if (bytes >= kMappedMin) {
            p_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (p_) { n_ = bytes; mapped_ = true; }
            return;
        }
        p_ = static_cast<uint8_t*>(std::malloc(bytes));
        if (p_) n_ = bytes;
    }
    uint8_t* data() { return p_; }
    const uint8_t* data() const { return p_; }
    size_t size() const { return n_; }
    explicit operator bool() const { return p_ != nullptr; }

private:
    static constexpr size_t kMappedMin = 1024 * 1024;
    void release() {
        if (!p_) return;
        if (mapped_) VirtualFree(p_, 0, MEM_RELEASE);
        else std::free(p_);
        p_ = nullptr; n_ = 0; mapped_ = false;
    }
    uint8_t* p_ = nullptr;
    size_t n_ = 0;
    bool mapped_ = false;
};

// 抓帧绘制专用的高精度光标轨迹点（100ns 时间戳 + 屏幕物理坐标）。
// 独立于 CursorSample（毫秒 / 归一化坐标），不改变导出与 .ygproj 数据格式。
struct CursorTracePoint {
    int64_t time100ns = 0;
    int x = 0;
    int y = 0;
};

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
    // 实测写帧数与因输出线程落后而跳过的槽位数（诊断用：0 表示全程无掉帧）
    int64_t videoFrames = 0;
    int64_t missedSlots = 0;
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
    void resetStartCancel();
    void cancelStart();
    bool isStartCancelled() const { return startCancelled_.load(); }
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
    // CLI 自测：DXGI 光标形状解码（颜色/单色）与 CPU 合成器（alpha/XOR/边界裁切）
    static int runCursorCompositeTest();
    // CLI 自测：脏矩形光标合成零残影（连续移动/出界/半出界/底图更新/无光标）
    static int runCursorDirtyTest();

private:
    // 采集线程产出的一帧：NV12（光标已按帧同步合成）
    struct CapturedFrame {
        int64_t capture100ns = 0;
        std::shared_ptr<const PixelBuf> nv12;
    };
    void captureThreadMain();
    // 从池中取一个可写的输出尺寸缓冲（use_count==1 即空闲），池只被采集线程访问
    std::shared_ptr<PixelBuf> acquireCaptureBuffer();
    void pushCapturedFrame(CapturedFrame&& frame);
    bool popCapturedFrame(int64_t upto100ns, CapturedFrame& out);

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
    std::vector<CursorTracePoint> cursorTrace_; // 与 cursorSamples_ 共用 cursorMu_，仅供抓帧插值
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
    std::thread captureThread_;
    std::thread sysAudioThread_;
    std::thread micAudioThread_;

    // 采集/输出解耦（参考 snow-shot output_schedule.rs + capture_queue.rs）：
    // 采集线程按显示器刷新率抓帧，深度 2 的帧槽只保留最新一帧；输出线程按槽位时间
    // 精确出帧，PTS = 槽位下标 × 10000000/fps，与采集到达时刻和墙钟抖动彻底无关。
    std::atomic<bool> captureStop_{ false };
    std::mutex capMu_;
    std::condition_variable capCv_;
    std::deque<CapturedFrame> capInbox_;
    std::vector<std::shared_ptr<PixelBuf>> capPool_; // 仅采集线程访问
    std::atomic<int64_t> capturedFrames_{ 0 };
    std::atomic<int64_t> missedSlots_{ 0 };
    std::atomic<int64_t> videoFramesWritten_{ 0 };
    // 采集线程完成 DXGI/WGC 初始化后回报就绪（start() 必须等到此刻才敢说「可以录了」）
    std::mutex capReadyMu_;
    std::condition_variable capReadyCv_;
    bool capReady_ = false;
    bool capFailed_ = false;
    std::atomic<bool> startCancelled_{ false };
};

} // namespace yg
