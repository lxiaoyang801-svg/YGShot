#pragma once
#include "common.h"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace yg {

// snow-shot 风格的 WGC 显示器采集管线：
// - 后台线程 + 有界帧队列，UI 线程只取最新完成帧；
// - 支持显示器区域裁剪、光标开关、dirty region 与 HDR→SDR；
// - pause() 会等待采集线程确认在途帧处理完毕并清空待消费帧。
class WgcMonitorCapturer {
public:
    WgcMonitorCapturer();
    ~WgcMonitorCapturer();

    WgcMonitorCapturer(const WgcMonitorCapturer&) = delete;
    WgcMonitorCapturer& operator=(const WgcMonitorCapturer&) = delete;

    bool init(HMONITOR monitor, RECT cropInMonitor, bool includeCursor,
              std::wstring* outError = nullptr);

    // 取最新一帧到调用方自顶向下 32bpp BGRA 缓冲区；无新帧时返回 false。
    bool captureLatestFrameBgra(uint32_t* dstBgra, bool* outUpdated = nullptr);

    // 暂停并确认在途帧清空。成功后才允许显示 hover 预览。
    bool pause();
    bool resume();
    bool isActive() const;
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace yg
