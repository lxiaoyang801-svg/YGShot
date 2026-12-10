#pragma once
#include "common.h"

namespace yg {

// 运行时检测当前 Windows 系统是否支持 WGC 单窗口纯净捕获（要求 Windows 10 1903 Build 18362+）
// 通过动态加载 combase.dll / d3d11.dll 实现，无静态 WinRT 依赖，低版本系统可安全启动并返回明确原因
bool isWgcWindowCaptureSupported(std::wstring* outReason = nullptr);

// 轻量纯 COM/ABI Windows.Graphics.Capture 单窗口纯净捕获器：
// - 只捕获目标 HWND 自身画面，其他遮挡窗口/通知弹窗绝不入镜
// - 拖动或缩放目标窗口时自动跟随，使用 CreateFreeThreaded 可直接在录屏工作线程运行
class WgcWindowCapturer {
public:
    WgcWindowCapturer();
    ~WgcWindowCapturer();

    WgcWindowCapturer(const WgcWindowCapturer&) = delete;
    WgcWindowCapturer& operator=(const WgcWindowCapturer&) = delete;

    // 初始化单窗口捕获会话；失败时 outError 返回清晰中文诊断原因
    bool init(HWND targetHwnd, std::wstring* outError = nullptr);

    // 初始化显示器区域捕获会话（双显卡笔记本零闪烁高速捕获，GPU CopySubresourceRegion 仅拷贝选区）
    bool initForMonitor(HMONITOR hMon, RECT cropInMon, std::wstring* outError = nullptr);

    // 抓取最新一帧（若窗口/屏幕静止无更新，outChanged=false 并复用上一有效帧不黑屏）
    // 输出为自顶向下紧密排列的 32bpp BGRA
    bool grabLatestFrameBgra(std::vector<uint8_t>& outBgra, int& outW, int& outH, bool* outChanged = nullptr);

    // 获取当前目标窗口在屏幕上的实时物理外框（用于更新蓝框与光标相对归一化坐标）
    bool getTargetWindowRect(RECT& outScreenRect) const;

    HWND targetHwnd() const { return targetHwnd_; }
    void close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    HWND targetHwnd_ = nullptr;
};

} // namespace yg
