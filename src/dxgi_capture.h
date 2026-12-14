#pragma once
#include "common.h"

namespace yg {

// 基于 DXGI Desktop Duplication 的高速多屏抓屏器（单线程 UI 线程调用）
// 遇到旋转屏 / HDR / UAC / 锁屏 / 远程桌面 / 设备丢失等任何异常均安全返回 false，由调用方无缝回退 GDI BitBlt
class DxgiCapturer {
public:
    static DxgiCapturer& instance();

    // 静默预热 DXGI 设备与输出复制管线（建议程序启动进入空闲后调用）
    void warmup();

    // 尝试高速抓取完整虚拟桌面；成功返回 true，失败返回 false（不修改或半成品不提交）
    // requireFreshFrame=true 时强制要求本帧为 DWM 新提交帧（用于隐藏自绘层后抓纯净底层桌面）
    bool captureVirtualScreen(RECT& outVirtualBounds, ImageBuffer& outImage, bool requireFreshFrame = false);

    // 尝试非阻塞高速抓取指定屏幕物理矩形到调用方 32bpp BGRA 缓冲区（用于 60FPS 长截图采样）
    // 若 outFrameUpdated 非空，仅当显卡确实提交了新帧时置为 true（静止画面可零拷贝跳过后续处理）
    bool captureRectToBgra(const RECT& screenRect, uint32_t* dstBgra, bool* outFrameUpdated = nullptr);

    // 仅释放 CPU 侧整屏帧缓存（保留 D3D11/DXGI 管线以维持下次抓屏秒开）
    void clearFrameCache();

    // 显式释放全部 D3D11 / DXGI COM 资源（必须在 CoUninitialize 之前调用）
    void release();

private:
    DxgiCapturer() = default;
    ~DxgiCapturer();
    DxgiCapturer(const DxgiCapturer&) = delete;
    DxgiCapturer& operator=(const DxgiCapturer&) = delete;

    struct OutputDup;

    bool initForBounds(const RECT& bounds);
    bool acquireOutputFrame(OutputDup& out, UINT timeoutMs, bool requireFreshFrame, bool* outFresh = nullptr);

    bool initialized_ = false;
    ULONGLONG failCooldownUntilMs_ = 0;
    RECT cachedBounds_{};
    std::vector<std::unique_ptr<OutputDup>> outputs_;
};

} // namespace yg
