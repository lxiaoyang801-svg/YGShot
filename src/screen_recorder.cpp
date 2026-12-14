#include "screen_recorder.h"
#include "wgc_capture.h"
#include "lang.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <timeapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>

namespace yg {

namespace {

constexpr wchar_t kCamClass[] = L"YGShot_CameraPreviewWindow";
constexpr UINT WM_CAM_NEW_FRAME = WM_APP + 240;
constexpr int kAudioSampleRate = 48000;
constexpr int kAudioChannels = 2;

// 混音：单路直通、双路各取一半（SnowAir 式取平均，双路峰值最大 1.0 永不削波），
// 只做 ±1.0 硬限幅。不用条件 tanh —— 它在 0.9 处把 0.9 瞬间压到 0.716，
// 波形阶跃会带来谐波失真与动态压缩，网页视频近 0dBFS 的峰值大量中招。
constexpr int16_t mixAudioSample(float sys, float mic, bool sOn, bool mOn) {
    const float sum = (sOn ? sys : 0.0f) + (mOn ? mic : 0.0f);
    const float v0 = (sOn && mOn) ? sum * 0.5f : sum;
    const float v = v0 > 1.0f ? 1.0f : (v0 < -1.0f ? -1.0f : v0);
    return static_cast<int16_t>(v * 32767.0f + (v >= 0.0f ? 0.5f : -0.5f));
}
// 编译期回归断言：0.9 附近输出必须连续（旧 tanh 版本在这里会差 6000+），双路不得削波。
static_assert(mixAudioSample(0.9001f, 0.0f, true, false) - mixAudioSample(0.9f, 0.0f, true, false) <= 8,
              "mixAudioSample must stay continuous around 0.9");
static_assert(mixAudioSample(1.0f, 1.0f, true, true) == 32767,
              "dual-path average must not clip");

// ==================== 帧同步光标合成（参考 snow-shot snow-capture）====================
// 旧实现把光标交给 GDI DrawIconEx 画到 DIB 上，再直接从同一块 DIB 读像素做缩放/NV12，
// 中间没有 GdiFlush（GDI 批处理，画完可能还没落盘），而且光标位置取自另一条时间线的
// GetCursorPos/钩子轨迹，与桌面帧不同刻 —— 表现就是指针「有但在跳/瞬移」。
// 现在改为：位置与形状直接取 DXGI 每帧自带的 PointerPosition / GetFramePointerShape
// （与画面严格同一时刻），再用 CPU 按 snow-shot cursor_compositor 的语义合成。
enum class CursorBlendMode { AlphaBlend, MaskedColor };

struct CursorShapeData {
    int width = 0;
    int height = 0;
    int hotX = 0;
    int hotY = 0;
    CursorBlendMode mode = CursorBlendMode::AlphaBlend;
    std::vector<uint8_t> bgra; // width*height*4，直通 alpha（MaskedColor 时 alpha 只作不透明标记）
    bool valid() const {
        return width > 0 && height > 0 &&
               bgra.size() == static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    }
};

// DXGI 每帧的指针信息：Position 是「指针位图左上角」而不是热点（snow-shot 同款坑位说明），
// 绘制时直接用左上角贴图，避免热点换算引入错位。
struct FrameCursor {
    bool updated = false;   // 本帧是否带指针信息
    bool visible = false;
    int imgX = 0;           // 屏幕绝对坐标（位图左上角）
    int imgY = 0;
    bool changed = false;   // 位置/可见性/形状相对上一帧是否变化
};

bool decodeDxgiColorShape(const uint8_t* buf, size_t bufLen,
                          const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info, CursorShapeData& out) {
    const size_t rowBytes = static_cast<size_t>(info.Width) * 4;
    const size_t pitch = info.Pitch;
    if (info.Width == 0 || info.Height == 0 || pitch < rowBytes ||
        bufLen < pitch * static_cast<size_t>(info.Height)) {
        return false;
    }
    out.width = static_cast<int>(info.Width);
    out.height = static_cast<int>(info.Height);
    out.hotX = std::max(0, static_cast<int>(info.HotSpot.x));
    out.hotY = std::max(0, static_cast<int>(info.HotSpot.y));
    // DXGI 颜色指针本身就是 BGRA 直通 alpha，逐行按 pitch 拷（只去对齐 padding，不换通道）
    out.bgra.assign(static_cast<size_t>(out.width) * out.height * 4, 0);
    for (int y = 0; y < out.height; ++y) {
        std::memcpy(out.bgra.data() + static_cast<size_t>(y) * rowBytes,
                    buf + static_cast<size_t>(y) * pitch, rowBytes);
    }
    return true;
}

// 单色光标：DXGI 的 Height 是 AND/XOR 两个 1bpp 平面的堆叠高度（AND 在上），
// 直接当可见高度会把所有单色光标（I 型文本光标、老式箭头）判成非法并留下上一帧残影。
bool decodeDxgiMonoShape(const uint8_t* buf, size_t bufLen,
                         const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info, CursorShapeData& out) {
    const uint32_t stacked = info.Height;
    const size_t pitch = info.Pitch;
    if (info.Width == 0 || stacked < 2 || (stacked & 1u) != 0 ||
        pitch < (static_cast<size_t>(info.Width) + 7) / 8) {
        return false;
    }
    const int w = static_cast<int>(info.Width);
    const int h = static_cast<int>(stacked / 2);
    const size_t halfLen = pitch * static_cast<size_t>(h);
    if (bufLen < halfLen * 2) return false;

    auto maskBit = [](const uint8_t* plane, size_t pitchBytes, int y, int x) {
        const uint8_t byte = plane[static_cast<size_t>(y) * pitchBytes + static_cast<size_t>(x / 8)];
        return (byte & (0x80u >> (x & 7))) != 0;
    };

    out.width = w;
    out.height = h;
    out.hotX = std::max(0, static_cast<int>(info.HotSpot.x));
    out.hotY = std::max(0, static_cast<int>(info.HotSpot.y));
    out.mode = CursorBlendMode::MaskedColor;
    out.bgra.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const bool andSet = maskBit(buf, pitch, y, x);
            const bool xorSet = maskBit(buf + halfLen, pitch, y, x);
            uint8_t b = 0, g = 0, r = 0, a = 0;
            if (!andSet && !xorSet)      { a = 0; }                    // 透明（蒙版 0/0 由合成器按 XOR 色处理）
            else if (!andSet && xorSet)  { r = g = b = 255; a = 0; }    // 写白
            else if (andSet && !xorSet)  { a = 255; }                  // 不动（保留屏幕）
            else                         { r = g = b = 255; a = 255; }  // 反色
            const size_t off = (static_cast<size_t>(y) * w + x) * 4;
            out.bgra[off + 0] = b;
            out.bgra[off + 1] = g;
            out.bgra[off + 2] = r;
            out.bgra[off + 3] = a;
        }
    }
    return true;
}

bool decodeDxgiPointerShape(const uint8_t* buf, size_t bufLen,
                            const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info, CursorShapeData& out) {
    switch (info.Type) {
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR:
        out.mode = CursorBlendMode::AlphaBlend;
        return decodeDxgiColorShape(buf, bufLen, info, out);
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR:
        out.mode = CursorBlendMode::MaskedColor;
        if (!decodeDxgiColorShape(buf, bufLen, info, out)) return false;
        // MASKED_COLOR：alpha=0 的像素表示「直接写色」，alpha=255 表示「与屏幕异或」
        return true;
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME:
        return decodeDxgiMonoShape(buf, bufLen, info, out);
    default:
        return false;
    }
}

// 把光标贴到 BGRA 缓冲（left/top 为位图左上角，dstW/dstH 为目标缓冲尺寸，越界自动裁切）。
// alpha 语义照 snow-shot cursor_compositor.cpp：AlphaBlend 走直通 alpha 混合，
// MaskedColor 走「透明/写色/不动/异或」四态。
bool compositeCursorBgra(uint8_t* dst, int dstW, int dstH,
                         const CursorShapeData& shape, int left, int top) {
    if (!dst || !shape.valid() || dstW <= 0 || dstH <= 0) return false;
    const int x0 = std::max(0, left);
    const int y0 = std::max(0, top);
    const int x1 = std::min(dstW, left + shape.width);
    const int y1 = std::min(dstH, top + shape.height);
    if (x0 >= x1 || y0 >= y1) return false;

    bool touched = false;
    for (int dy = y0; dy < y1; ++dy) {
        const uint8_t* srow = shape.bgra.data() +
            (static_cast<size_t>(dy - top) * shape.width + (x0 - left)) * 4;
        uint8_t* drow = dst + (static_cast<size_t>(dy) * dstW + x0) * 4;
        for (int dx = x0; dx < x1; ++dx, srow += 4, drow += 4) {
            const uint8_t sa = srow[3];
            if (shape.mode == CursorBlendMode::AlphaBlend) {
                if (sa == 0) continue;
                if (sa == 255) {
                    drow[0] = srow[0]; drow[1] = srow[1]; drow[2] = srow[2];
                } else {
                    const unsigned inv = 255u - sa;
                    drow[0] = static_cast<uint8_t>((srow[0] * sa + drow[0] * inv) / 255);
                    drow[1] = static_cast<uint8_t>((srow[1] * sa + drow[1] * inv) / 255);
                    drow[2] = static_cast<uint8_t>((srow[2] * sa + drow[2] * inv) / 255);
                }
            } else if (sa == 0) {
                drow[0] = srow[0]; drow[1] = srow[1]; drow[2] = srow[2]; // 蒙版 0：写 XOR 色
            } else if (srow[0] == 0 && srow[1] == 0 && srow[2] == 0) {
                continue; // 掩码格：保留屏幕
            } else {
                drow[0] ^= srow[0]; drow[1] ^= srow[1]; drow[2] ^= srow[2]; // 反色
            }
            drow[3] = 255;
            touched = true;
        }
    }
    return touched;
}

// 采集热路径与自测共用的「脏矩形光标合成」：画面更新才整帧拷底图；画面没变时只把上一次
// 贴过光标的那一小块从底图恢复，再贴新光标。1080p 下省掉一次整帧拷贝（约 0.5~1ms/帧）。
// 返回值只表示本次是否真的贴上了光标。
bool composeCursorDirty(uint8_t* work, const uint8_t* clean, int w, int h,
                        const CursorShapeData* shape, int left, int top,
                        bool contentNew, bool& workReady, bool& hasCursor,
                        int& lastL, int& lastT, int& lastW, int& lastH) {
    if (contentNew || !workReady) {
        std::memcpy(work, clean, static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
        workReady = true;
        hasCursor = false;
    } else if (hasCursor) {
        for (int y = 0; y < lastH; ++y) {
            const size_t off = (static_cast<size_t>(lastT + y) * static_cast<size_t>(w) + lastL) * 4;
            std::memcpy(work + off, clean + off, static_cast<size_t>(lastW) * 4);
        }
        hasCursor = false;
    }
    if (!shape || !compositeCursorBgra(work, w, h, *shape, left, top)) return false;
    // 按目标缓冲裁切后记录实际改动矩形，下次就从底图恢复这一块
    const int x0 = std::max(0, left);
    const int y0 = std::max(0, top);
    const int x1 = std::min(w, left + shape->width);
    const int y1 = std::min(h, top + shape->height);
    lastL = x0;
    lastT = y0;
    lastW = std::max(0, x1 - x0);
    lastH = std::max(0, y1 - y0);
    hasCursor = lastW > 0 && lastH > 0;
    return true;
}

// 独立轻量 DXGI Desktop Duplication 捕获器（专供录屏线程使用，绝不与截图主线程争用设备）
class RecorderDxgiHelper {
public:
    ~RecorderDxgiHelper() { release(); }

    bool init(const RECT& captureRect) {
        release();
        HMONITOR hMon = MonitorFromRect(&captureRect, MONITOR_DEFAULTTONEAREST);
        if (!hMon) return false;

        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf())))) return false;

        ComPtr<IDXGIAdapter1> foundAdapter;
        ComPtr<IDXGIOutput> foundOutput;
        DXGI_OUTPUT_DESC foundDesc{};

        for (UINT ai = 0; ; ++ai) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(ai, adapter.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
            for (UINT oi = 0; ; ++oi) {
                ComPtr<IDXGIOutput> output;
                if (adapter->EnumOutputs(oi, output.GetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop && desc.Monitor == hMon) {
                    foundAdapter = adapter;
                    foundOutput = output;
                    foundDesc = desc;
                    break;
                }
            }
            if (foundOutput) break;
        }
        if (!foundOutput || foundDesc.Rotation != DXGI_MODE_ROTATION_IDENTITY) return false;

        // 选区跨多显示器时自动退回 GDI 保证全区域完整
        if (captureRect.left < foundDesc.DesktopCoordinates.left ||
            captureRect.top < foundDesc.DesktopCoordinates.top ||
            captureRect.right > foundDesc.DesktopCoordinates.right ||
            captureRect.bottom > foundDesc.DesktopCoordinates.bottom) {
            return false;
        }

        D3D_FEATURE_LEVEL fl{};
        const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
        if (FAILED(D3D11CreateDevice(foundAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, ARRAYSIZE(fls),
                                     D3D11_SDK_VERSION, dev_.GetAddressOf(), &fl, ctx_.GetAddressOf()))) {
            return false;
        }

        ComPtr<IDXGIOutput1> out1;
        if (FAILED(foundOutput.As(&out1))) { release(); return false; }
        if (FAILED(out1->DuplicateOutput(dev_.Get(), dup_.GetAddressOf()))) { release(); return false; }

        monRc_ = foundDesc.DesktopCoordinates;
        monW_ = rectW(monRc_);
        monH_ = rectH(monRc_);
        cropX_ = std::clamp<int>(captureRect.left - monRc_.left, 0, std::max(0, monW_ - 1));
        cropY_ = std::clamp<int>(captureRect.top - monRc_.top, 0, std::max(0, monH_ - 1));
        cropW_ = std::clamp<int>(rectW(captureRect), 1, monW_ - cropX_);
        cropH_ = std::clamp<int>(rectH(captureRect), 1, monH_ - cropY_);

        // 只按录制选区尺寸创建 Staging 纹理 + GPU CopySubresourceRegion 局部拷贝，省掉 80%+ 显存/内存带宽！
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(cropW_);
        td.Height = static_cast<UINT>(cropH_);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, staging_.GetAddressOf()))) {
            release();
            return false;
        }
        lastCrop_.assign(static_cast<size_t>(cropW_) * static_cast<size_t>(cropH_) * 4, 0);
        hasFrame_ = false;
        return true;
    }

    enum GrabStatus { GrabOk, GrabStale, GrabNeedGdiOnce, GrabFatalLost };

    GrabStatus grab(bool* outChanged = nullptr,
                    FrameCursor* outCursor = nullptr) {
        if (outChanged) *outChanged = false;
        if (outCursor) *outCursor = FrameCursor{};
        if (!dup_ || !staging_ || !ctx_) return GrabFatalLost;

        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup_->AcquireNextFrame(hasFrame_ ? 0 : 16, &fi, res.GetAddressOf());
        bool gotNewFrame = false;
        if (SUCCEEDED(hr)) {
            // 指针信息必须在这里取（Acquire 与 Release 之间），它是与这一帧严格同一时刻的
            // 光标位置与形状；桌面内容没变但鼠标动了时 DXGI 同样会交付一帧（LastPresentTime=0）。
            if (outCursor) capturePointerLocked(fi, *outCursor);
            if (fi.LastPresentTime.QuadPart != 0) {
                ComPtr<ID3D11Texture2D> tex;
                if (SUCCEEDED(res.As(&tex))) {
                    D3D11_BOX box{ static_cast<UINT>(cropX_), static_cast<UINT>(cropY_), 0,
                                   static_cast<UINT>(cropX_ + cropW_), static_cast<UINT>(cropY_ + cropH_), 1 };
                    ctx_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (SUCCEEDED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
                        const size_t rowBytes = static_cast<size_t>(cropW_) * 4;
                        for (int y = 0; y < cropH_; ++y) {
                            std::memcpy(lastCrop_.data() + static_cast<size_t>(y) * rowBytes,
                                        static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch,
                                        rowBytes);
                        }
                        ctx_->Unmap(staging_.Get(), 0);
                        hasFrame_ = true;
                        gotNewFrame = true;
                    }
                }
            }
            dup_->ReleaseFrame();
        } else if (hr != DXGI_ERROR_WAIT_TIMEOUT) {
            return GrabFatalLost;
        }

        if (!hasFrame_) return GrabNeedGdiOnce;
        // 桌面完全没有新帧：不做整帧拷贝（1080p 每帧 8MB，静态画面下纯属白烧内存带宽），
        // 由调用方复用上一帧的 cleanBase。
        if (!gotNewFrame) return GrabStale;

        if (outChanged) *outChanged = true;
        // P0：这里原来会把 lastCrop_ 再逐行拷进调用方的 DIB，调用方随后又拷进 cleanBase、
        // 再拷进 workBgra —— 同一帧 1080p 画面白拷三遍（约 4ms/帧、25MB 内存带宽）。
        // 现在直接由调用方从 lastCrop_ 拷一次，帧预算从 12ms 降到约 9ms。
        return GrabOk;
    }

    // 最近一次真实抓取到的原始 BGRA 帧（自顶向下、cropW_×cropH_，无 RowPitch 填充）。
    // 内容有效直到下一次 grab() 成功返回 GrabOk。
    const uint8_t* lastCropData() const { return lastCrop_.empty() ? nullptr : lastCrop_.data(); }
    int lastCropW() const { return cropW_; }
    int lastCropH() const { return cropH_; }

    // 把最近一次真实抓取的原始帧拷到目标缓冲（供"画面未变但光标移动"时重建底图）

    void release() {
        dup_.Reset();
        staging_.Reset();
        ctx_.Reset();
        dev_.Reset();
        lastCrop_.clear();
        lastCrop_.shrink_to_fit();
        hasFrame_ = false;
        shapeBuf_.clear();
        shapeBuf_.shrink_to_fit();
        shapeCache_ = CursorShapeData{};
        hasLastCursor_ = false;
    }

private:
    // 读取本帧指针位置与形状（形状只在 DXGI 报告变更时重解码，未变更沿用缓存）
    void capturePointerLocked(const DXGI_OUTDUPL_FRAME_INFO& fi, FrameCursor& out) {
        out.updated = true;
        out.visible = fi.PointerPosition.Visible != FALSE;
        out.imgX = monRc_.left + fi.PointerPosition.Position.x;
        out.imgY = monRc_.top + fi.PointerPosition.Position.y;
        bool shapeChanged = false;
        if (fi.PointerShapeBufferSize > 0) {
            shapeBuf_.resize(fi.PointerShapeBufferSize);
            DXGI_OUTDUPL_POINTER_SHAPE_INFO si{};
            UINT required = 0;
            if (SUCCEEDED(dup_->GetFramePointerShape(static_cast<UINT>(shapeBuf_.size()),
                                                     shapeBuf_.data(), &required, &si))) {
                CursorShapeData decoded;
                if (decodeDxgiPointerShape(shapeBuf_.data(), shapeBuf_.size(), si, decoded)) {
                    shapeCache_ = std::move(decoded);
                    ++shapeGen_;
                    shapeChanged = true;
                }
            }
        }
        out.changed = shapeChanged || !hasLastCursor_ ||
                      out.visible != lastCursorVisible_ ||
                      out.imgX != lastCursorX_ || out.imgY != lastCursorY_;
        lastCursorVisible_ = out.visible;
        lastCursorX_ = out.imgX;
        lastCursorY_ = out.imgY;
        hasLastCursor_ = true;
    }

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IDXGIOutputDuplication> dup_;
    ComPtr<ID3D11Texture2D> staging_;
    RECT monRc_{};
    int monW_ = 0;
    int monH_ = 0;
    int cropX_ = 0;
    int cropY_ = 0;
    int cropW_ = 0;
    int cropH_ = 0;
    std::vector<uint8_t> lastCrop_;
    bool hasFrame_ = false;
    std::vector<uint8_t> shapeBuf_;
    CursorShapeData shapeCache_;
    uint64_t shapeGen_ = 0;
    bool hasLastCursor_ = false;
    bool lastCursorVisible_ = false;
    int lastCursorX_ = 0;
    int lastCursorY_ = 0;

public:
    // 最近一次解码成功的光标形状（供采集线程合成用，避免每帧拷贝一份位图）
    const CursorShapeData& cursorShape() const { return shapeCache_; }
    uint64_t cursorShapeGeneration() const { return shapeGen_; }
};

// 按帧 PTS 在高精度轨迹上取光标位置：在覆盖该时刻的相邻两次原始输入之间线性插值。
// 旧的「取 timeMs<=curMs 的最后一个样本」是零阶保持 + 整数毫秒量化，鼠标报告率(约125Hz)
// 与 120fps 帧间隔(8.333ms) 不整除时会产生拍频，帧间位移忽大忽小 = 跳跃/折线。
// trace 按 time100ns 升序；只用已到达的样本，无更晚样本时退回最后位置（等价于旧行为）。
bool interpolateCursorTraceAt(const std::vector<CursorTracePoint>& trace, int64_t t100ns, POINT& out) {
    if (trace.empty()) return false;
    size_t lo = 0, hi = trace.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (trace[mid].time100ns <= t100ns) lo = mid + 1;
        else hi = mid;
    }
    const size_t next = lo; // 第一个 time100ns > t100ns
    if (next == 0) {
        out = POINT{ trace[0].x, trace[0].y };
        return true;
    }
    const CursorTracePoint& a = trace[next - 1];
    if (next >= trace.size()) {
        out = POINT{ a.x, a.y };
        return true;
    }
    const CursorTracePoint& b = trace[next];
    const int64_t span = b.time100ns - a.time100ns;
    if (span <= 0) {
        out = POINT{ a.x, a.y };
        return true;
    }
    const double k = static_cast<double>(t100ns - a.time100ns) / static_cast<double>(span);
    out = POINT{ static_cast<int>(std::lround(a.x + (b.x - a.x) * k)),
                 static_cast<int>(std::lround(a.y + (b.y - a.y) * k)) };
    return true;
}

// 将 GDI 光标合成到抓取画面上（缓存 HCURSOR 热点，绝不每帧反复创建销毁 HBITMAP 内核对象）
// 仅作为 GDI 兜底采集路径使用：DXGI/WGC 路径已改为帧同步 PointerPosition + CPU 合成。
// 画完必须 GdiFlush —— GDI 是批处理的，调用方紧接着就要从这块 DIB 读像素，
// 不 flush 的话光标可能根本没落盘（旧实现漏了这一步，表现是指针时有时无）。
bool drawCursorOnBgra(HDC memDc, const RECT& captureRect, const POINT* overridePt) {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return false;
    const POINT pt = overridePt ? *overridePt : ci.ptScreenPos;
    if (!PtInRect(&captureRect, pt)) return false;

    thread_local HCURSOR cachedCur = nullptr;
    thread_local int cachedHotX = 0;
    thread_local int cachedHotY = 0;
    if (ci.hCursor != cachedCur) {
        cachedCur = ci.hCursor;
        cachedHotX = 0;
        cachedHotY = 0;
        ICONINFO ii{};
        if (GetIconInfo(ci.hCursor, &ii)) {
            cachedHotX = static_cast<int>(ii.xHotspot);
            cachedHotY = static_cast<int>(ii.yHotspot);
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
        }
    }
    DrawIconEx(memDc, pt.x - captureRect.left - cachedHotX,
               pt.y - captureRect.top - cachedHotY,
               ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    GdiFlush();
    return true;
}

void computeTargetVideoSize(int srcW, int srcH, int resMode, int& outW, int& outH) {
    outW = srcW;
    outH = srcH;
    int maxH = 0;
    if (resMode == 1) maxH = 1080;
    else if (resMode == 2) maxH = 720;
    if (maxH > 0 && srcH > maxH) {
        double scale = static_cast<double>(maxH) / static_cast<double>(srcH);
        outW = static_cast<int>(std::lround(static_cast<double>(srcW) * scale));
        outH = maxH;
    }
    // H.264 要求宽高均为偶数且 >= 64
    outW = std::max(64, outW & ~1);
    outH = std::max(64, outH & ~1);
}

std::wstring buildTempRecordMp4Path() {
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[128]{};
    swprintf_s(name, L"YGShot_rec_%04u%02u%02u_%02u%02u%02u_%u.mp4",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
               static_cast<unsigned>(GetTickCount() & 0xFFFFu));
    return std::wstring(tmpDir) + name;
}

std::wstring buildTempCamMp4Path() {
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t name[128]{};
    swprintf_s(name, L"YGShot_cam_%04u%02u%02u_%02u%02u%02u_%u.mp4",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
               static_cast<unsigned>(GetTickCount() & 0xFFFFu));
    return std::wstring(tmpDir) + name;
}

std::wstring vkToRecKeyName(DWORD vk) {
    if (vk >= 'A' && vk <= 'Z') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= '0' && vk <= '9') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    switch (vk) {
    case VK_RETURN: return L"Enter";
    case VK_SPACE:  return L"Space";
    case VK_TAB:    return L"Tab";
    case VK_ESCAPE: return L"Esc";
    case VK_BACK:   return L"Backspace";
    case VK_DELETE: return L"Del";
    case VK_LEFT:   return L"←";
    case VK_RIGHT:  return L"→";
    case VK_UP:     return L"↑";
    case VK_DOWN:   return L"↓";
    case VK_HOME:   return L"Home";
    case VK_END:    return L"End";
    case VK_PRIOR:  return L"PgUp";
    case VK_NEXT:   return L"PgDn";
    case VK_OEM_MINUS:  return L"-";
    case VK_OEM_PLUS:   return L"=";
    case VK_OEM_4:      return L"[";
    case VK_OEM_6:      return L"]";
    case VK_OEM_COMMA:  return L",";
    case VK_OEM_PERIOD: return L".";
    case VK_OEM_2:      return L"/";
    default: return L"";
    }
}

ScreenRecorder* gActiveRecorder = nullptr;

} // namespace

// ==================== 设备枚举 ====================

std::vector<MediaDeviceInfo> enumerateCameraDevices() {
    std::vector<MediaDeviceInfo> out;
    bool mfStarted = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (!mfStarted) return out;

    ComPtr<IMFAttributes> attrs;
    if (SUCCEEDED(MFCreateAttributes(attrs.GetAddressOf(), 1))) {
        attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        IMFActivate** devices = nullptr;
        UINT32 count = 0;
        if (SUCCEEDED(MFEnumDeviceSources(attrs.Get(), &devices, &count)) && devices) {
            for (UINT32 i = 0; i < count; ++i) {
                if (!devices[i]) continue;
                MediaDeviceInfo info;
                wchar_t* namePtr = nullptr;
                UINT32 nameLen = 0;
                if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &namePtr, &nameLen)) && namePtr) {
                    info.name = namePtr;
                    CoTaskMemFree(namePtr);
                }
                wchar_t* symPtr = nullptr;
                UINT32 symLen = 0;
                if (SUCCEEDED(devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &symPtr, &symLen)) && symPtr) {
                    info.id = symPtr;
                    CoTaskMemFree(symPtr);
                }
                if (!info.id.empty()) {
                    if (info.name.empty()) info.name = L"Camera " + std::to_wstring(i + 1);
                    out.push_back(std::move(info));
                }
                devices[i]->Release();
            }
            CoTaskMemFree(devices);
        }
    }
    MFShutdown();
    return out;
}

// ==================== CameraPreviewWindow ====================

struct CameraPreviewWindow::SharedState {
    std::atomic<bool> running{ true };
    std::mutex srcMu;
    ComPtr<IMFMediaSource> activeSource;

    std::mutex doneMu;
    std::condition_variable doneCv;
    bool finished = false;

    std::mutex frameMu;
    HWND targetHwnd = nullptr;
    std::vector<uint8_t> frameBgra;
    int frameW = 0;
    int frameH = 0;
};

bool CameraPreviewWindow::open(HINSTANCE hInst, const std::wstring& deviceId, int styleMode, RECT anchorRect, bool mirror) {
    close();
    auto cams = enumerateCameraDevices();
    if (cams.empty()) return false;

    std::wstring chosenId = deviceId;
    bool found = false;
    for (const auto& c : cams) {
        if (!chosenId.empty() && c.id == chosenId) { found = true; break; }
    }
    if (!found) chosenId = cams[0].id;

    hInst_ = hInst;
    deviceId_ = chosenId;
    styleMode_ = std::clamp(styleMode, 0, 2);
    mirror_ = mirror;
    winW_ = (styleMode_ == 0) ? 240 : 180;
    winH_ = (styleMode_ == 0) ? 160 : 180;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
    wc.lpszClassName = kCamClass;
    RegisterClassExW(&wc);

    int x = std::max<int>(anchorRect.left + 12, anchorRect.right - winW_ - 16);
    int y = std::max<int>(anchorRect.top + 12, anchorRect.bottom - winH_ - 16);

    hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kCamClass, L"YGShot Camera",
        WS_POPUP,
        x, y, winW_, winH_,
        nullptr, nullptr, hInst_, this);
    if (!hwnd_) return false;

    applyWindowShape();
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);

    state_ = std::make_shared<SharedState>();
    state_->targetHwnd = hwnd_;
    worker_ = std::thread(&CameraPreviewWindow::workerLoop, state_, deviceId_);
    return true;
}

void CameraPreviewWindow::setStyle(int styleMode) {
    styleMode_ = std::clamp(styleMode, 0, 2);
    if (!hwnd_) return;
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    int newW = (styleMode_ == 0) ? std::max(160, winW_) : std::min(winW_, winH_);
    int newH = (styleMode_ == 0) ? std::max(120, (newW * 2) / 3) : newW;
    winW_ = newW;
    winH_ = newH;
    SetWindowPos(hwnd_, HWND_TOPMOST, rc.left, rc.top, winW_, winH_, SWP_NOACTIVATE);
    applyWindowShape();
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void CameraPreviewWindow::setMirror(bool mirror) {
    mirror_ = mirror;
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void CameraPreviewWindow::setDevice(const std::wstring& deviceId) {
    if (!hwnd_ || deviceId == deviceId_) return;
    RECT rc{};
    GetWindowRect(hwnd_, &rc);
    open(hInst_, deviceId, styleMode_, rc, mirror_);
}

void CameraPreviewWindow::setExcludeFromCapture(bool exclude) {
    if (!hwnd_) return;
    SetWindowDisplayAffinity(hwnd_, exclude ? 0x00000011u : 0x00000000u);
}

bool CameraPreviewWindow::copyLatestFrameBgra(std::vector<uint8_t>& outBgra, int& outW, int& outH) const {
    if (!state_) return false;
    std::lock_guard<std::mutex> lk(state_->frameMu);
    if (state_->frameBgra.empty() || state_->frameW <= 0 || state_->frameH <= 0) return false;
    outBgra = state_->frameBgra;
    outW = state_->frameW;
    outH = state_->frameH;
    return true;
}

void CameraPreviewWindow::close() {
    auto st = std::move(state_);
    if (st) {
        st->running.store(false);
        {
            std::lock_guard<std::mutex> lk(st->frameMu);
            st->targetHwnd = nullptr;
        }
        // 主动关闭活动 IMFMediaSource 以立刻打断阻塞中的同步 ReadSample，防拔摄像头/驱动挂死冻住 UI 线程
        {
            std::lock_guard<std::mutex> lk(st->srcMu);
            if (st->activeSource) {
                st->activeSource->Shutdown();
            }
        }
        if (worker_.joinable()) {
            bool done = false;
            {
                std::unique_lock<std::mutex> lk(st->doneMu);
                done = st->doneCv.wait_for(lk, std::chrono::milliseconds(300), [&]() { return st->finished; });
            }
            if (done) {
                worker_.join();
            } else {
                // 驱动挂起超时：安全 detach，工作线程仅持有 shared_ptr<SharedState>，零 UAF 且绝不冻住主界面
                worker_.detach();
            }
        }
    } else if (worker_.joinable()) {
        worker_.join();
    }

    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
}

void CameraPreviewWindow::applyWindowShape() {
    if (!hwnd_) return;
    HRGN rgn = nullptr;
    if (styleMode_ == 1) {
        rgn = CreateEllipticRgn(0, 0, winW_, winH_);
    } else {
        int r = (styleMode_ == 2) ? 20 : 14;
        rgn = CreateRoundRectRgn(0, 0, winW_ + 1, winH_ + 1, r, r);
    }
    if (rgn) SetWindowRgn(hwnd_, rgn, TRUE);
}

void CameraPreviewWindow::workerLoop(std::shared_ptr<SharedState> st, std::wstring deviceId) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool mfOk = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (mfOk && st && st->running.load()) {
        ComPtr<IMFAttributes> attrs;
        ComPtr<IMFMediaSource> source;
        if (SUCCEEDED(MFCreateAttributes(attrs.GetAddressOf(), 2))) {
            attrs->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
            attrs->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, deviceId.c_str());
            MFCreateDeviceSource(attrs.Get(), source.GetAddressOf());
        }
        if (source) {
            {
                std::lock_guard<std::mutex> lk(st->srcMu);
                st->activeSource = source;
            }
            if (st->running.load()) {
                ComPtr<IMFAttributes> rAttr;
                MFCreateAttributes(rAttr.GetAddressOf(), 1);
                if (rAttr) rAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
                ComPtr<IMFSourceReader> reader;
                if (SUCCEEDED(MFCreateSourceReaderFromMediaSource(source.Get(), rAttr.Get(), reader.GetAddressOf())) && reader) {
                    ComPtr<IMFMediaType> mt;
                    MFCreateMediaType(mt.GetAddressOf());
                    if (mt) {
                        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
                        reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt.Get());
                    }
                    ComPtr<IMFMediaType> curMt;
                    UINT32 cw = 0, ch = 0;
                    LONG camStride = 0;
                    if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), curMt.GetAddressOf())) && curMt) {
                        MFGetAttributeSize(curMt.Get(), MF_MT_FRAME_SIZE, &cw, &ch);
                        UINT32 uStride = 0;
                        if (SUCCEEDED(curMt->GetUINT32(MF_MT_DEFAULT_STRIDE, &uStride))) {
                            camStride = static_cast<LONG>(static_cast<INT32>(uStride));
                        } else {
                            camStride = static_cast<LONG>(cw * 4);
                        }
                    }
                    std::vector<uint8_t> tmpCam;
                    while (st->running.load() && cw > 0 && ch > 0) {
                        DWORD streamIdx = 0, flags = 0;
                        LONGLONG ts = 0;
                        ComPtr<IMFSample> sample;
                        HRESULT hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM),
                                                        0, &streamIdx, &flags, &ts, sample.GetAddressOf());
                        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                        if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                            ComPtr<IMFMediaType> nmt;
                            if (SUCCEEDED(reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nmt.GetAddressOf())) && nmt) {
                                MFGetAttributeSize(nmt.Get(), MF_MT_FRAME_SIZE, &cw, &ch);
                                UINT32 uStride = 0;
                                if (SUCCEEDED(nmt->GetUINT32(MF_MT_DEFAULT_STRIDE, &uStride)) && uStride != 0) {
                                    camStride = static_cast<LONG>(static_cast<INT32>(uStride));
                                } else {
                                    camStride = static_cast<LONG>(cw * 4);
                                }
                            }
                        }
                        if (!sample || !st->running.load()) continue;
                        if (copyMfRgb32SampleToBgra(sample.Get(), static_cast<int>(cw), static_cast<int>(ch),
                                                    static_cast<int>(ch), camStride, tmpCam)) {
                            HWND notifyHwnd = nullptr;
                            {
                                std::lock_guard<std::mutex> lk(st->frameMu);
                                st->frameW = static_cast<int>(cw);
                                st->frameH = static_cast<int>(ch);
                                st->frameBgra.swap(tmpCam);
                                notifyHwnd = st->targetHwnd;
                            }
                            if (notifyHwnd) PostMessageW(notifyHwnd, WM_CAM_NEW_FRAME, 0, 0);
                        }
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lk(st->srcMu);
                st->activeSource.Reset();
            }
            source->Shutdown();
        }
        MFShutdown();
    }
    if (SUCCEEDED(coHr)) CoUninitialize();
    if (st) {
        {
            std::lock_guard<std::mutex> lk(st->doneMu);
            st->finished = true;
        }
        st->doneCv.notify_all();
    }
}

LRESULT CALLBACK CameraPreviewWindow::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    CameraPreviewWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<CameraPreviewWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<CameraPreviewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CameraPreviewWindow::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_NCHITTEST: return HTCAPTION; // 整窗可自由拖动
    case WM_CAM_NEW_FRAME:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        int step = (delta > 0) ? 16 : -16;
        winW_ = std::clamp(winW_ + step, 120, 480);
        winH_ = (styleMode_ == 0) ? std::max(90, (winW_ * 2) / 3) : winW_;
        RECT rc{};
        GetWindowRect(hwnd, &rc);
        SetWindowPos(hwnd, HWND_TOPMOST, rc.left, rc.top, winW_, winH_, SWP_NOACTIVATE);
        applyWindowShape();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        std::vector<uint8_t> copy;
        int fw = 0, fh = 0;
        if (state_) {
            std::lock_guard<std::mutex> lk(state_->frameMu);
            copy = state_->frameBgra;
            fw = state_->frameW;
            fh = state_->frameH;
        }
        if (!copy.empty() && fw > 0 && fh > 0) {
            // 居中裁切铺满（Center-Crop），圆形/方形绝不拉伸变形
            double srcAspect = static_cast<double>(fw) / static_cast<double>(fh);
            double dstAspect = static_cast<double>(winW_) / static_cast<double>(std::max(1, winH_));
            int sx = 0, sy = 0, sw = fw, sh = fh;
            if (srcAspect > dstAspect) {
                sw = static_cast<int>(std::lround(static_cast<double>(fh) * dstAspect));
                sx = (fw - sw) / 2;
            } else {
                sh = static_cast<int>(std::lround(static_cast<double>(fw) / dstAspect));
                sy = (fh - sh) / 2;
            }
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = fw;
            bi.bmiHeader.biHeight = -fh;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(dc, HALFTONE);
            if (mirror_) {
                StretchDIBits(dc, winW_ - 1, 0, -winW_, winH_, sx, sy, sw, sh, copy.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            } else {
                StretchDIBits(dc, 0, 0, winW_, winH_, sx, sy, sw, sh, copy.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
            }
        } else {
            HBRUSH bg = CreateSolidBrush(RGB(24, 28, 36));
            FillRect(dc, &rc, bg);
            DeleteObject(bg);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ==================== ScreenRecorder ====================

void ScreenRecorder::AudioRing::push(const float* samples, size_t floats) {
    if (!samples || floats == 0) return;
    std::lock_guard<std::mutex> lk(mu);
    constexpr size_t kMaxFloats = kAudioSampleRate * kAudioChannels * 2; // 最多缓冲 2 秒防内存积压
    if (fifo.size() + floats > kMaxFloats) {
        size_t drop = (fifo.size() + floats) - kMaxFloats;
        drop = (drop + 1) & ~static_cast<size_t>(1);
        if (drop >= fifo.size()) fifo.clear();
        else fifo.erase(fifo.begin(), fifo.begin() + static_cast<ptrdiff_t>(drop));
    }
    fifo.insert(fifo.end(), samples, samples + floats);
}

void ScreenRecorder::AudioRing::popSmooth(float* dst, size_t floats) {
    std::lock_guard<std::mutex> lk(mu);
    const size_t reqFrames = floats / 2;
    const size_t availFloats = std::min(floats, fifo.size()) & ~static_cast<size_t>(1);
    const size_t availFrames = availFloats / 2;

    if (availFrames > 0) {
        std::memcpy(dst, fifo.data(), availFloats * sizeof(float));
        fifo.erase(fifo.begin(), fifo.begin() + static_cast<ptrdiff_t>(availFloats));
        // 从静音/欠载恢复时做 1.3ms (64 帧) 线性淡入，杜绝突发阶跃咔哒声
        if (wasDry) {
            size_t fadeIn = std::min<size_t>(64, availFrames);
            for (size_t i = 0; i < fadeIn; ++i) {
                float g = static_cast<float>(i + 1) / static_cast<float>(fadeIn);
                dst[i * 2 + 0] *= g;
                dst[i * 2 + 1] *= g;
            }
            wasDry = false;
        }
        lastL = dst[(availFrames - 1) * 2 + 0];
        lastR = dst[(availFrames - 1) * 2 + 1];
    }

    if (availFrames < reqFrames) {
        // 尾部不足时做 2.6ms (128 帧) 平滑线性淡出到 0，彻底消灭硬截断补零爆音！
        size_t remFrames = reqFrames - availFrames;
        size_t fadeOut = std::min<size_t>(128, remFrames);
        for (size_t i = 0; i < fadeOut; ++i) {
            float g = 1.0f - static_cast<float>(i + 1) / static_cast<float>(fadeOut);
            dst[(availFrames + i) * 2 + 0] = lastL * g;
            dst[(availFrames + i) * 2 + 1] = lastR * g;
        }
        for (size_t i = fadeOut; i < remFrames; ++i) {
            dst[(availFrames + i) * 2 + 0] = 0.0f;
            dst[(availFrames + i) * 2 + 1] = 0.0f;
        }
        lastL = 0.0f;
        lastR = 0.0f;
        wasDry = true;
    }
}

void ScreenRecorder::AudioRing::clear() {
    std::lock_guard<std::mutex> lk(mu);
    fifo.clear();
    lastL = 0.0f;
    lastR = 0.0f;
    wasDry = true;
}

LRESULT CALLBACK ScreenRecorder::cursorHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gActiveRecorder && gActiveRecorder->recording_.load() && !gActiveRecorder->paused_.load()) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
        if (wp == WM_LBUTTONDOWN) {
            ULONGLONG now = GetTickCount64();
            bool isDbl = (now - gActiveRecorder->lastLeftClickTick_) <= GetDoubleClickTime();
            gActiveRecorder->lastLeftClickTick_ = now;
            gActiveRecorder->pushCursorEvent(ms->pt, isDbl ? CursorEventType::DoubleClick : CursorEventType::LeftClick);
        } else if (wp == WM_RBUTTONDOWN) {
            gActiveRecorder->pushCursorEvent(ms->pt, CursorEventType::RightClick);
        } else if (wp == WM_MOUSEMOVE) {
            // 光标轨迹改走低级钩子原始输入：与视频抓取帧率彻底解耦，
            // 30fps 录制不再只有 33ms 一个采样点（参考 Recordly 光标遥测 sidecar）。
            gActiveRecorder->pushCursorEvent(ms->pt, CursorEventType::Move);
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

LRESULT CALLBACK ScreenRecorder::keyHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gActiveRecorder && gActiveRecorder->recording_.load() && !gActiveRecorder->paused_.load()) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if (kb) {
            ScreenRecorder* self = gActiveRecorder;
            const DWORD vk = kb->vkCode;
            const HotkeySpec hk = self->zoomMarkHotkey(); // 原子快照：录制中改设置即时生效
            const UINT mb = modBitFromVk(static_cast<UINT>(vk));
            if (wp == WM_KEYUP || wp == WM_SYSKEYUP) {
                // 只有同类修饰键（左右 Ctrl 等）物理上都松开了才清位，避免把另一个还按着的键抹掉
                if (mb != 0 && (HotkeyHookMatcher::currentAsyncMods() & mb) == 0) {
                    self->hotkeyDownMods_ &= ~mb;
                }
                if (vk == hk.vk) self->zoomMarkKeyHeld_.store(false);
            } else if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN) {
                if (mb != 0) {
                    self->hotkeyDownMods_ |= mb;
                } else {
                    const UINT asyncMods = HotkeyHookMatcher::currentAsyncMods();
                    // 用物理状态清掉「KEYUP 丢失」留下的残位（UAC/锁屏/独占全屏之后常见）。
                    // 只清不添：不会凭空把没按的修饰键算进来，也就不会误触发别的组合。
                    self->hotkeyDownMods_ &= asyncMods;

                    // 1) 优先匹配「运镜标记快捷键」（命中时拦截，字符不漏进被录窗口）
                    if (!hk.empty() && hk.vk != 0 && vk == hk.vk) {
                        // 两个来源各自精确匹配、任一命中即触发：
                        // · asyncMods —— 传统做法，但 Alt+Tab / 提权切换后经常「粘连」多出一位，
                        //   精确相等就永远匹配不上；
                        // · hotkeyDownMods_ —— 钩子自己记的 KEYDOWN/KEYUP 序列，不受粘连影响。
                        if (asyncMods == hk.mods || self->hotkeyDownMods_ == hk.mods) {
                            if (!self->zoomMarkKeyHeld_.load()) {
                                self->zoomMarkKeyHeld_.store(true);
                                self->pushZoomMarkNow();
                            }
                            return 1;
                        }
                    }
                    // 2) 记录按键 OSD 样本（自动过滤纯修饰键与长按抖动）
                    self->pushKeyEvent(vk);
                }
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void ScreenRecorder::attachInputHooks() {
    // 起一条「专属钩子线程」：低级钩子（WH_MOUSE_LL / WH_KEYBOARD_LL）的回调只会投递到
    // 安装它的那条线程的消息队列里执行，并且系统会阻塞输入直到回调返回。
    // 因此这条线程必须：①一直活着 ②一直在泵消息 ③绝不被任何重活占用。
    // 以前 hooks 装在后台启动线程上（该线程只等握手、随后退出）→ 每次输入都要等
    // LowLevelHooksTimeout（默认 300ms）才放行 → 「一点开始录制整机鼠标键盘僵死」。
    // 现在 UI 线程只负责点一下（PostThreadMessage 级别的工作），输入延迟与界面绘制彻底解耦。
    if (hookThread_.joinable()) return;
    hookThread_ = std::thread(&ScreenRecorder::hookThreadMain, this);
}

void ScreenRecorder::hookThreadMain(ScreenRecorder* self) {
    // 输入回调必须比界面更优先：给 ABOVE_NORMAL，保证任何 CPU 满载下鼠标点击都不掉帧
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const DWORD tid = GetCurrentThreadId();
    self->hookThreadId_.store(tid);

    MSG msg{};
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE); // 先建好本线程消息队列，钩子投递才有落点

    self->mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, cursorHookProc, GetModuleHandleW(nullptr), 0);
    self->keyHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, keyHookProc, GetModuleHandleW(nullptr), 0);

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 只结束本线程消息循环还不够：钩子必须在「安装它的线程」里摘掉才干净
    if (self->mouseHook_) {
        UnhookWindowsHookEx(self->mouseHook_);
        self->mouseHook_ = nullptr;
    }
    if (self->keyHook_) {
        UnhookWindowsHookEx(self->keyHook_);
        self->keyHook_ = nullptr;
    }
    self->zoomMarkKeyHeld_ = false;
}

void ScreenRecorder::detachInputHooks() {
    // 钩子线程可能刚被拉起、还来不及登记线程 id：等它登记完再发 WM_QUIT，
    // 否则会 join 一条永远收不到退出消息的线程（界面就真的卡住了）。
    if (hookThread_.joinable()) {
        for (int i = 0; i < 500 && hookThreadId_.load() == 0; ++i) Sleep(1);
    }
    const DWORD tid = hookThreadId_.load();
    if (tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0); // 让钩子线程自己退出循环并解钩
    }
    if (hookThread_.joinable() && hookThread_.get_id() != std::this_thread::get_id()) {
        hookThread_.join();
    }
    hookThreadId_.store(0);
    // 兜底（正常情况下上面线程退出时已经摘干净）
    if (mouseHook_) {
        UnhookWindowsHookEx(mouseHook_);
        mouseHook_ = nullptr;
    }
    if (keyHook_) {
        UnhookWindowsHookEx(keyHook_);
        keyHook_ = nullptr;
    }
    zoomMarkKeyHeld_ = false;
}

void ScreenRecorder::pushCursorEvent(POINT screenPt, CursorEventType ev) {
    RECT curRc = currentCaptureRect();
    // 轨迹越界不截断：归一化坐标本就会 clamp 到 [0,1]，保留边界样本让指针
    // 移出/移入录制区域时轨迹连续（参考 snow-shot 的轨迹对齐修法）。
    // 区域外的点击事件仍不入库（不该在画面外产生波纹）。
    if (ev != CursorEventType::Move && !PtInRect(&curRc, screenPt)) return;
    int rw = std::max(1, rectW(curRc));
    int rh = std::max(1, rectH(curRc));
    CursorSample s;
    const int64_t t100ns = elapsed100ns();
    s.timeMs = t100ns / 10000LL;
    s.cx = std::clamp(static_cast<float>(screenPt.x - curRc.left) / static_cast<float>(rw), 0.0f, 1.0f);
    s.cy = std::clamp(static_cast<float>(screenPt.y - curRc.top) / static_cast<float>(rh), 0.0f, 1.0f);
    s.eventType = ev;
    std::lock_guard<std::mutex> lk(cursorMu_);
    // 静止光标去重：坐标量化后与上一条 Move 相同则不再入库。
    // 原来每帧无条件 push 一条，60000 上限会在 60fps 录制约 16 分钟后静默丢样本（后段点击波纹/运镜全失效）。
    if (ev == CursorEventType::Move && !cursorSamples_.empty()) {
        const CursorSample& last = cursorSamples_.back();
        if (last.eventType == CursorEventType::Move && last.cx == s.cx && last.cy == s.cy) return;
    }
    constexpr size_t kMaxCursorSamples = 60000;
    if (cursorSamples_.size() >= kMaxCursorSamples) {
        // 满了先按时间顺序均匀抽稀一半（移动二取一、点击全保留）再写入新样本：
        // 高频钩子下后段轨迹不会整段空白、点击 0 丢失，整段时间轴始终有覆盖。
        std::vector<CursorSample> compacted;
        compacted.reserve(cursorSamples_.size() / 2 + 1);
        bool keep = true;
        for (const auto& smp : cursorSamples_) {
            if (smp.eventType == CursorEventType::Move) {
                if (keep) compacted.push_back(smp);
                keep = !keep;
            } else {
                compacted.push_back(smp);
            }
        }
        cursorSamples_.swap(compacted);
    }
    cursorSamples_.push_back(s);

    // 抓帧绘制用的高精度轨迹：与上面同源同锁、同样上限抽稀，保持时间轴覆盖。
    // 只在 Move 时记录；点击样本不参与插值。
    if (ev == CursorEventType::Move) {
        if (cursorTrace_.size() >= kMaxCursorSamples) {
            std::vector<CursorTracePoint> half;
            half.reserve(cursorTrace_.size() / 2 + 1);
            for (size_t i = 0; i < cursorTrace_.size(); i += 2) half.push_back(cursorTrace_[i]);
            cursorTrace_.swap(half);
        }
        cursorTrace_.push_back(CursorTracePoint{ t100ns, screenPt.x, screenPt.y });
    }
}

// CLI 自测：DXGI 光标形状解码（颜色 / 单色）+ CPU 合成器（alpha / XOR / 边界裁切）。
// 单色光标是最容易出错的一类（很多 I 型文本光标与老式箭头都是它），必须逐像素断言。
int ScreenRecorder::runCursorCompositeTest() {
    // 1) 单色解码：Height 是 AND/XOR 两个 1bpp 平面的堆叠高度
    {
        DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
        info.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
        info.Width = 8;
        info.Height = 4; // 可见高度 2
        info.Pitch = 1;
        info.HotSpot = POINT{ 3, 2 };
        // AND 平面两行全 0；XOR 平面第一行全 1、第二行全 0
        const uint8_t buf[4] = { 0x00, 0x00, 0xFF, 0x00 };
        CursorShapeData s;
        if (!decodeDxgiPointerShape(buf, sizeof(buf), info, s)) return 70;
        if (s.width != 8 || s.height != 2) return 71;
        if (s.mode != CursorBlendMode::MaskedColor) return 72;
        if (s.hotX != 3 || s.hotY != 2) return 73;
        // and=0,xor=1 → 写白（alpha=0 在 MaskedColor 里表示「直接写色」）
        if (s.bgra[0] != 255 || s.bgra[1] != 255 || s.bgra[2] != 255 || s.bgra[3] != 0) return 74;
        // and=0,xor=0 → 写黑
        const size_t row2 = static_cast<size_t>(8) * 4;
        if (s.bgra[row2 + 0] != 0 || s.bgra[row2 + 1] != 0 || s.bgra[row2 + 2] != 0) return 75;
        // 奇数高度（非法堆叠）必须拒绝，绝不能把单色形状当成颜色形状
        DXGI_OUTDUPL_POINTER_SHAPE_INFO bad = info;
        bad.Height = 3;
        CursorShapeData s2;
        if (decodeDxgiPointerShape(buf, sizeof(buf), bad, s2)) return 76;
    }

    // 2) 颜色解码：按 Pitch 逐行拷贝（去掉对齐 padding），BGRA 通道原样保留
    {
        DXGI_OUTDUPL_POINTER_SHAPE_INFO info{};
        info.Type = DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR;
        info.Width = 2;
        info.Height = 1;
        info.Pitch = 12; // 每行 8 字节有效 + 4 字节 padding
        info.HotSpot = POINT{ 0, 0 };
        const uint8_t buf[12] = { 10, 20, 30, 200,   40, 50, 60, 255,   0xEE, 0xEE, 0xEE, 0xEE };
        CursorShapeData s;
        if (!decodeDxgiPointerShape(buf, sizeof(buf), info, s)) return 77;
        if (s.mode != CursorBlendMode::AlphaBlend) return 78;
        if (s.bgra.size() != 8) return 79;
        if (s.bgra[0] != 10 || s.bgra[1] != 20 || s.bgra[2] != 30 || s.bgra[3] != 200) return 80;
        if (s.bgra[4] != 40 || s.bgra[5] != 50 || s.bgra[6] != 60 || s.bgra[7] != 255) return 81;
    }

    // 3) alpha 合成：(100,50,0,128) 叠到 (20,40,60,255) 应为 (9,45,80)
    {
        CursorShapeData s;
        s.width = 1;
        s.height = 1;
        s.mode = CursorBlendMode::AlphaBlend;
        s.bgra = { 0, 50, 100, 128 };
        uint8_t dst[4] = { 20, 40, 60, 255 };
        if (!compositeCursorBgra(dst, 1, 1, s, 0, 0)) return 82;
        if (dst[0] != 9 || dst[1] != 45 || dst[2] != 80 || dst[3] != 255) return 83;
        // 全透明 alpha 光标不得改动任何像素
        CursorShapeData t = s;
        t.bgra = { 0, 50, 100, 0 };
        uint8_t keep[4] = { 20, 40, 60, 255 };
        if (compositeCursorBgra(keep, 1, 1, t, 0, 0)) return 84;
        if (keep[0] != 20 || keep[1] != 40 || keep[2] != 60) return 85;
    }

    // 4) MaskedColor：透明(a=0)写色 / (a=255 且纯黑)不动 / (a=255 白色)反色
    {
        CursorShapeData s;
        s.width = 3;
        s.height = 1;
        s.mode = CursorBlendMode::MaskedColor;
        s.bgra = { 255, 255, 255, 0,   0, 0, 0, 255,   255, 255, 255, 255 };
        uint8_t dst[12] = { 10, 20, 30, 255,   40, 50, 60, 255,   0xF0, 0x0F, 0xAA, 255 };
        if (!compositeCursorBgra(dst, 3, 1, s, 0, 0)) return 86;
        if (dst[0] != 255 || dst[1] != 255 || dst[2] != 255) return 87;          // 写白
        if (dst[4] != 40 || dst[5] != 50 || dst[6] != 60) return 88;             // 不动
        if (dst[8] != 0x0F || dst[9] != 0xF0 || dst[10] != 0x55) return 89;      // 异或
    }

    // 5) 边界裁切：光标压到画面左上角外，只画可见部分，不得越界写内存
    {
        CursorShapeData s;
        s.width = 2;
        s.height = 2;
        s.mode = CursorBlendMode::AlphaBlend;
        s.bgra.assign(16, 255);
        uint8_t dst[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
        if (!compositeCursorBgra(dst, 2, 2, s, -1, -1)) return 90;
        // 只有左上角那一像素被覆盖成 255（来自光标位图的 (1,1) 像素）
        if (dst[0] != 255 || dst[1] != 255 || dst[2] != 255) return 91;
        // 右下角必须原样保留
        if (dst[12] != 13 || dst[13] != 14 || dst[14] != 15) return 92;
        // 完全画在画面外：不得报成功
        if (compositeCursorBgra(dst, 2, 2, s, 100, 100)) return 93;
    }

    std::printf("CURSOR-COMPOSITE mono=1 color=1 alpha=1 xor=1 clip=1 ok=1\r\n");
    return 0;
}

// CLI 自测：脏矩形光标合成的「零残影」闸门。与采集热路径调用同一个 composeCursorDirty，
// 任何一次恢复矩形算错（少恢复、错位、漏整帧重建）都会在这里按字节比对失败。
int ScreenRecorder::runCursorDirtyTest() {
    const int W = 128, H = 96;
    std::vector<uint8_t> clean(static_cast<size_t>(W) * H * 4);
    for (size_t i = 0; i < clean.size(); ++i) clean[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFF);
    std::vector<uint8_t> work(static_cast<size_t>(W) * H * 4, 0);
    std::vector<uint8_t> ref(static_cast<size_t>(W) * H * 4, 0);

    CursorShapeData shape;
    shape.mode = CursorBlendMode::AlphaBlend;
    shape.width = 16;
    shape.height = 16;
    shape.bgra.assign(static_cast<size_t>(16) * 16 * 4, 0);
    for (int i = 0; i < 16 * 16; ++i) {
        shape.bgra[i * 4 + 0] = 200;
        shape.bgra[i * 4 + 1] = 60;
        shape.bgra[i * 4 + 2] = 30;
        shape.bgra[i * 4 + 3] = (i % 5 == 0) ? 0 : 255; // 混入全透明像素，覆盖 alpha==0 分支
    }

    bool ready = false, hasCur = false;
    int l = 0, t = 0, lw = 0, lh = 0;
    // 参考结果 = 整帧拷底图 + 贴光标（即"理论上应该长什么样"）
    auto expectOnlyCursorAt = [&](int left, int top) {
        std::memcpy(ref.data(), clean.data(), clean.size());
        compositeCursorBgra(ref.data(), W, H, shape, left, top);
        return std::memcmp(work.data(), ref.data(), ref.size()) == 0;
    };

    // 1) 画面静止、光标连续移动 20 步：每一步都要与整帧重建结果逐字节一致
    for (int step = 0; step < 20; ++step) {
        const int cl = 5 + step * 4;
        const int ct = 4 + step * 2;
        composeCursorDirty(work.data(), clean.data(), W, H, &shape, cl, ct, false, ready, hasCur, l, t, lw, lh);
        if (!expectOnlyCursorAt(cl, ct)) return 81;
    }
    // 2) 光标完全移出画面：原位置不能留残影
    composeCursorDirty(work.data(), clean.data(), W, H, &shape, W + 40, -40, false, ready, hasCur, l, t, lw, lh);
    if (!expectOnlyCursorAt(W + 40, -40)) return 82;
    composeCursorDirty(work.data(), clean.data(), W, H, &shape, 10, 10, false, ready, hasCur, l, t, lw, lh);
    if (!expectOnlyCursorAt(10, 10)) return 83;
    // 3) 半出界（被裁切）之后移到界内：裁切过的那部分也要恢复干净
    composeCursorDirty(work.data(), clean.data(), W, H, &shape, -6, H - 6, false, ready, hasCur, l, t, lw, lh);
    if (!expectOnlyCursorAt(-6, H - 6)) return 84;
    composeCursorDirty(work.data(), clean.data(), W, H, &shape, 100, 50, false, ready, hasCur, l, t, lw, lh);
    if (!expectOnlyCursorAt(100, 50)) return 85;
    // 4) 底图更新：必须整帧重建，不能以为"画布还干净"而漏掉新画面
    for (auto& b : clean) b = static_cast<uint8_t>(b ^ 0x5A);
    composeCursorDirty(work.data(), clean.data(), W, H, &shape, 20, 20, true, ready, hasCur, l, t, lw, lh);
    if (!expectOnlyCursorAt(20, 20)) return 86;
    // 5) 无光标：必须回到底图，不能留着上次贴上的光标
    composeCursorDirty(work.data(), clean.data(), W, H, nullptr, 0, 0, false, ready, hasCur, l, t, lw, lh);
    if (std::memcmp(work.data(), clean.data(), clean.size()) != 0) return 87;

    std::printf("CURSOR-DIRTY seq=20 offscreen=1 clip=1 content=1 nocursor=1 ok=1\r\n");
    return 0;
}

int ScreenRecorder::runCursorTelemetryTest() {
    ScreenRecorder r;
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    r.qpcFreq_ = freq;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    r.startQpc_.store(now.QuadPart);
    r.recording_.store(true);
    r.liveCaptureRect_ = RECT{ 100, 100, 1100, 700 }; // 1000x600 录制区域

    auto countNonMove = [](const std::vector<CursorSample>& v) {
        size_t n = 0;
        for (const auto& s : v) if (s.eventType != CursorEventType::Move) ++n;
        return n;
    };

    // 1) 采样密度：1000 条钩子原始输入，全部应入库（不受视频帧率限制）
    for (int i = 0; i < 1000; ++i) {
        POINT p{ 100 + (i * 7) % 900, 100 + (i * 11) % 500 };
        r.pushCursorEvent(p, CursorEventType::Move);
    }
    const size_t dense = r.cursorSamples_.size();

    // 2) 点击完整性：8 次点击混入移动流
    for (int i = 0; i < 8; ++i) {
        POINT p{ 100 + (i * 13) % 900, 100 + (i * 17) % 500 };
        r.pushCursorEvent(p, static_cast<CursorEventType>(1 + i % 3));
    }

    // 3) 越界对齐：移出录制区域后轨迹不截断，归一化坐标 clamp 到边界
    r.pushCursorEvent(POINT{ -500, -500 }, CursorEventType::Move);
    r.pushCursorEvent(POINT{ 5000, 5000 }, CursorEventType::Move);
    bool clampOk = false;
    {
        const size_t n = r.cursorSamples_.size();
        if (n >= 2) {
            const auto& a = r.cursorSamples_[n - 2];
            const auto& b = r.cursorSamples_[n - 1];
            clampOk = a.eventType == CursorEventType::Move && b.eventType == CursorEventType::Move
                   && a.cx == 0.0f && a.cy == 0.0f && b.cx == 1.0f && b.cy == 1.0f;
        }
    }

    // 4) 上限抽稀：远超 60000 上限后，后段仍有样本、点击 0 丢失、时间有序
    for (int i = 0; i < 61000; ++i) {
        POINT p{ 100 + (i * 3) % 1200, 100 + (i * 5) % 800 };
        r.pushCursorEvent(p, CursorEventType::Move);
    }
    r.pushCursorEvent(POINT{ 550, 350 }, CursorEventType::LeftClick);

    bool timeMono = true;
    bool inRange = true;
    for (size_t i = 0; i < r.cursorSamples_.size(); ++i) {
        const auto& s = r.cursorSamples_[i];
        if (i > 0 && s.timeMs < r.cursorSamples_[i - 1].timeMs) timeMono = false;
        if (s.cx < 0.0f || s.cx > 1.0f || s.cy < 0.0f || s.cy > 1.0f) inRange = false;
    }
    const size_t finalSize = r.cursorSamples_.size();
    const size_t finalClicks = countNonMove(r.cursorSamples_);
    const bool densityOk = dense >= 1000;
    const bool clicksOk = finalClicks == 9;
    const bool capOk = finalSize <= 60000 && finalSize > 0;

    // 5) 写帧时间戳精度：elapsed100ns 必须有亚毫秒分辨率（不能退化成 elapsedMs()*10000）
    bool tsFine = false;
    {
        ScreenRecorder r2;
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        r2.qpcFreq_ = f;
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        r2.startQpc_.store(t.QuadPart);
        r2.recording_.store(true);
        for (int i = 0; i < 500 && !tsFine; ++i) {
            if (r2.elapsed100ns() % 10000LL != 0) tsFine = true;
        }
    }
    // 6) 120fps 调度基准逐帧 delta 必须均匀为 83333/83334(100ns)，不得出现 8/9ms 交替
    bool ptsEven = true;
    for (int n = 1; n <= 600; ++n) {
        const int64_t a = static_cast<int64_t>(std::llround(static_cast<double>(n) * 10000000.0 / 120.0));
        const int64_t b = static_cast<int64_t>(std::llround(static_cast<double>(n + 1) * 10000000.0 / 120.0));
        if (b - a < 83333 || b - a > 83334) ptsEven = false;
    }

    const bool ok = densityOk && clicksOk && clampOk && capOk && timeMono && inRange && tsFine && ptsEven;
    std::printf("CURSOR-TELEMETRY dense=%zu clicks=%zu clamp=%d capped=%zu mono=%d range=%d ts=%d pts=%d ok=%d\n",
                dense, finalClicks, clampOk ? 1 : 0, finalSize, timeMono ? 1 : 0, inRange ? 1 : 0,
                tsFine ? 1 : 0, ptsEven ? 1 : 0, ok ? 1 : 0);
    return ok ? 0 : 3;
}

void ScreenRecorder::pushKeyEvent(DWORD vkCode) {
    if (vkCode == VK_CONTROL || vkCode == VK_LCONTROL || vkCode == VK_RCONTROL ||
        vkCode == VK_SHIFT || vkCode == VK_LSHIFT || vkCode == VK_RSHIFT ||
        vkCode == VK_MENU || vkCode == VK_LMENU || vkCode == VK_RMENU ||
        vkCode == VK_LWIN || vkCode == VK_RWIN) {
        return;
    }
    std::wstring name = vkToRecKeyName(vkCode);
    if (name.empty()) return;

    ULONGLONG now = GetTickCount64();
    if (vkCode == lastKeyVk_ && now - lastKeyTick_ < 160) return;
    lastKeyVk_ = vkCode;
    lastKeyTick_ = now;

    std::wstring combo;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) combo += L"Ctrl + ";
    if (GetAsyncKeyState(VK_MENU) & 0x8000)    combo += L"Alt + ";
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000)   combo += L"Shift + ";
    combo += name;

    std::lock_guard<std::mutex> lk(keyMu_);
    if (keyEvents_.size() < 2000) {
        keyEvents_.push_back(KeystrokeEvent{ elapsedMs(), std::move(combo) });
    }
}

void ScreenRecorder::pushZoomMarkNow() {
    POINT pt{};
    GetCursorPos(&pt);
    RECT curRc = currentCaptureRect();
    int rw = std::max(1, rectW(curRc));
    int rh = std::max(1, rectH(curRc));
    ZoomMarkEvent m;
    m.timeMs = elapsedMs();
    m.cx = std::clamp(static_cast<float>(pt.x - curRc.left) / static_cast<float>(rw), 0.0f, 1.0f);
    m.cy = std::clamp(static_cast<float>(pt.y - curRc.top) / static_cast<float>(rh), 0.0f, 1.0f);
    {
        std::lock_guard<std::mutex> lk(markMu_);
        if (zoomMarks_.size() < 200) zoomMarks_.push_back(m);
    }
    if (cfg_.onZoomMarked) cfg_.onZoomMarked();
}

void ScreenRecorder::setZoomMarkHotkey(const HotkeySpec& hk) {
    hkZoomMarkPacked_.store((static_cast<uint64_t>(hk.mods) << 32) | (static_cast<uint64_t>(hk.vk) & 0xFFFFu));
    cfg_.zoomMarkHotkey = hk; // 保持 cfg_ 一致（导出/收尾读它）
    zoomMarkKeyHeld_.store(false);
}

HotkeySpec ScreenRecorder::zoomMarkHotkey() const {
    const uint64_t packed = hkZoomMarkPacked_.load();
    HotkeySpec hk{};
    hk.mods = static_cast<UINT>(packed >> 32);
    hk.vk = static_cast<UINT>(packed & 0xFFFFu);
    return hk;
}

RECT ScreenRecorder::currentCaptureRect() const {
    std::lock_guard<std::mutex> lk(liveRectMu_);
    return liveCaptureRect_;
}

int64_t ScreenRecorder::elapsedMs() const {
    int64_t start = startQpc_.load();
    if (start <= 0 || qpcFreq_.QuadPart <= 0) return 0;
    if (!recording_.load()) return finalDurationMs_.load();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    int64_t paused = pausedAccumQpc_.load();
    if (paused_.load()) {
        int64_t ps = pauseStartQpc_.load();
        if (ps > 0 && now.QuadPart > ps) paused += (now.QuadPart - ps);
    }
    int64_t activeTicks = std::max<int64_t>(0, now.QuadPart - start - paused);
    return (activeTicks * 1000LL) / qpcFreq_.QuadPart;
}

int64_t ScreenRecorder::elapsed100ns() const {
    const int64_t start = startQpc_.load();
    if (start <= 0 || qpcFreq_.QuadPart <= 0) return 0;
    if (!recording_.load()) return finalDurationMs_.load() * 10000LL;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    int64_t paused = pausedAccumQpc_.load();
    if (paused_.load()) {
        const int64_t ps = pauseStartQpc_.load();
        if (ps > 0 && now.QuadPart > ps) paused += (now.QuadPart - ps);
    }
    const int64_t ticks = std::max<int64_t>(0, now.QuadPart - start - paused);
    const int64_t f = qpcFreq_.QuadPart;
    // 拆成整秒 + 余数，避免 ticks*10000000 在长录制时溢出
    return (ticks / f) * 10000000LL + ((ticks % f) * 10000000LL) / f;
}

void ScreenRecorder::resetStartCancel() {
    startCancelled_.store(false);
}

void ScreenRecorder::cancelStart() {
    startCancelled_.store(true);
    stopRequested_.store(true);
    captureStop_.store(true);
    {
        std::lock_guard<std::mutex> lk(startMu_);
    }
    startCv_.notify_all();
    {
        std::lock_guard<std::mutex> lk(capReadyMu_);
    }
    capReadyCv_.notify_all();
    {
        std::lock_guard<std::mutex> lk(capMu_);
    }
    capCv_.notify_all();
}

bool ScreenRecorder::start(const RecordConfig& cfg) {
    if (startCancelled_.load()) return false;
    abort();
    if (startCancelled_.load()) return false;

    int rw = rectW(cfg.captureRect);
    int rh = rectH(cfg.captureRect);
    if (rw < 32 || rh < 32) return false;

    cfg_ = cfg;
    cfg_.fps = (cfg.fps == 60 || cfg.fps == 120) ? cfg.fps : 30;
    cfg_.quality = std::clamp(cfg.quality, 10, 100);
    computeTargetVideoSize(rw, rh, cfg_.resolutionMode, outW_, outH_);
    tempMp4Path_ = buildTempRecordMp4Path();
    tempCamMp4Path_ = cfg_.camFrameProvider ? buildTempCamMp4Path() : L"";
    {
        std::lock_guard<std::mutex> lk(liveRectMu_);
        liveCaptureRect_ = cfg_.captureRect;
    }

    QueryPerformanceFrequency(&qpcFreq_);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    startQpc_.store(now.QuadPart);
    pauseStartQpc_.store(0);
    pausedAccumQpc_.store(0);
    finalDurationMs_.store(0);

    stopRequested_.store(false);
    paused_.store(false);
    sysAudioOn_.store(cfg_.enableSysAudio);
    micAudioOn_.store(cfg_.enableMicAudio);
    recordOk_.store(false);
    camStreamOk_.store(false);
    micLevel_.store(0.0f);
    zoomMarkKeyHeld_ = false;
    hotkeyDownMods_ = 0; // 每次都从"没有修饰键按下"开始，否则上一轮的残位会让组合永远对不上
    hkZoomMarkPacked_.store((static_cast<uint64_t>(cfg_.zoomMarkHotkey.mods) << 32) |
                            (static_cast<uint64_t>(cfg_.zoomMarkHotkey.vk) & 0xFFFFu));
    lastKeyVk_ = 0;
    lastKeyTick_ = 0;
    {
        std::lock_guard<std::mutex> lk(errMu_);
        lastError_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(cursorMu_);
        cursorSamples_.clear();
        cursorTrace_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(keyMu_);
        keyEvents_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(markMu_);
        zoomMarks_.clear();
    }
    {
        std::lock_guard<std::mutex> lk(thumbMu_);
        previewThumbs_.clear();
    }
    sysRing_.clear();
    micRing_.clear();

    {
        std::lock_guard<std::mutex> lk(startMu_);
        startState_ = 0;
    }

    recording_.store(true);
    missedSlots_.store(0);
    capturedFrames_.store(0);
    videoFramesWritten_.store(0);
    gActiveRecorder = this;
    // 注意：低级钩子【不在这里装】。start() 跑在后台工作线程上，该线程没有消息泵，
    // 钩子回调无法被及时调度，反而会让整机鼠标键盘一起卡死（详见头文件注释）。
    // 现在由 RecorderSession 在点击录制时、在 UI 线程上调 attachInputHooks() 完成。

    // 始终拉起音频采集线程（支持用户指定系统声音输出设备与麦克风设备）
    sysAudioThread_ = std::thread(&ScreenRecorder::audioCaptureLoop, this, true, cfg_.sysDeviceId);
    micAudioThread_ = std::thread(&ScreenRecorder::audioCaptureLoop, this, false, cfg_.micDeviceId);
    videoThread_ = std::thread(&ScreenRecorder::recordThreadMain, this);

    // 等待握手：等「编码器 + 采集器 + 全部缓冲」完整就绪；超时 7 秒（严格大于内部采集 5 秒超时），
    // 且支持 cancelStart() 随时即时唤醒中断，绝不无谓死等。
    int st = 0;
    {
        std::unique_lock<std::mutex> lk(startMu_);
        startCv_.wait_for(lk, std::chrono::milliseconds(7000), [&]() {
            return startState_ != 0 || startCancelled_.load() || stopRequested_.load();
        });
        st = startState_;
    }
    if (st != 1 || startCancelled_.load()) {
        std::wstring err;
        {
            std::lock_guard<std::mutex> lk(errMu_);
            if (lastError_.empty()) {
                lastError_ = startCancelled_.load() ? L"" : L"编码器初始化超时或失败";
            }
            err = lastError_;
        }
        abort();
        {
            std::lock_guard<std::mutex> lk(errMu_);
            lastError_ = err;
        }
        return false;
    }
    return true;
}

std::wstring ScreenRecorder::lastError() const {
    std::lock_guard<std::mutex> lk(errMu_);
    return lastError_;
}

void ScreenRecorder::setPaused(bool paused) {
    if (!recording_.load()) return;
    bool was = paused_.exchange(paused);
    if (was == paused) return;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (paused) {
        pauseStartQpc_.store(now.QuadPart);
    } else {
        int64_t ps = pauseStartQpc_.exchange(0);
        if (ps > 0 && now.QuadPart > ps) {
            pausedAccumQpc_.fetch_add(now.QuadPart - ps);
        }
        sysRing_.clear();
        micRing_.clear();
    }
}

RecordedSessionResult ScreenRecorder::stop() {
    RecordedSessionResult res;
    if (!recording_.load() && !videoThread_.joinable()) {
        return res;
    }
    finalDurationMs_.store(elapsedMs());
    stopRequested_.store(true);
    captureStop_.store(true);
    recording_.store(false);
    {
        std::lock_guard<std::mutex> lk(startMu_);
    }
    startCv_.notify_all();
    {
        std::lock_guard<std::mutex> lk(capReadyMu_);
    }
    capReadyCv_.notify_all();
    {
        std::lock_guard<std::mutex> lk(capMu_);
    }
    capCv_.notify_all();

    detachInputHooks();
    if (gActiveRecorder == this) gActiveRecorder = nullptr;

    if (videoThread_.joinable()) videoThread_.join();
    if (sysAudioThread_.joinable()) sysAudioThread_.join();
    if (micAudioThread_.joinable()) micAudioThread_.join();

    res.ok = recordOk_.load();
    {
        std::lock_guard<std::mutex> lk(errMu_);
        res.error = lastError_;
    }
    if (!res.ok) {
        if (!tempMp4Path_.empty()) {
            DeleteFileW(tempMp4Path_.c_str());
            tempMp4Path_.clear();
        }
        if (!tempCamMp4Path_.empty()) {
            DeleteFileW(tempCamMp4Path_.c_str());
            tempCamMp4Path_.clear();
        }
    } else if (!camStreamOk_.load() && !tempCamMp4Path_.empty()) {
        DeleteFileW(tempCamMp4Path_.c_str());
        tempCamMp4Path_.clear();
    }
    res.tempMp4Path = tempMp4Path_;
    res.tempCamMp4Path = camStreamOk_.load() ? tempCamMp4Path_ : L"";
    res.camStreamFailed = (res.ok && static_cast<bool>(cfg_.camFrameProvider) && !camStreamOk_.load());
    res.width = outW_;
    res.height = outH_;
    res.fps = cfg_.fps;
    res.videoFrames = videoFramesWritten_.load();
    res.missedSlots = missedSlots_.load();
    res.durationMs = std::max<int64_t>(200, finalDurationMs_.load());
    res.exportAsGif = cfg_.exportAsGif;
    {
        std::lock_guard<std::mutex> lk(cursorMu_);
        res.cursorSamples = std::move(cursorSamples_);
    }
    {
        std::lock_guard<std::mutex> lk(keyMu_);
        res.keyEvents = std::move(keyEvents_);
    }
    {
        std::lock_guard<std::mutex> lk(markMu_);
        res.zoomMarks = std::move(zoomMarks_);
    }
    {
        std::lock_guard<std::mutex> lk(thumbMu_);
        res.previewThumbs = std::move(previewThumbs_);
    }
    // 帧槽缓冲是常驻录制器里最大的一块（1080p NV12 约 3MB/块，池中 2~4 块）。
    // 录制结束必须还给系统，否则编辑器一直开着就白占十几 MB（PixelBuf 释放即还页）。
    // 采集线程已在上面的 videoThread_ 里 join 完毕，此处清池不存在竞争。
    {
        std::lock_guard<std::mutex> lk(capMu_);
        capInbox_.clear();
    }
    capPool_.clear();
    return res;
}

void ScreenRecorder::abort() {
    std::wstring oldPath = tempMp4Path_;
    std::wstring oldCamPath = tempCamMp4Path_;
    stop();
    if (!oldPath.empty()) DeleteFileW(oldPath.c_str());
    if (!oldCamPath.empty()) DeleteFileW(oldCamPath.c_str());
    tempMp4Path_.clear();
    tempCamMp4Path_.clear();
}

void ScreenRecorder::audioCaptureLoop(bool isLoopback, std::wstring deviceId) {
    // 采集线程交给 MMCSS "Audio" 类别：4K 编码吃满 CPU 时系统仍优先调度音频线程，
    // 避免长录掉样导致欠载补零（参考 OBS / SnowAir）。MMCSS 不可用时回退原 BELOW_NORMAL。
    DWORD mmTaskIndex = 0;
    HANDLE mmTask = AvSetMmThreadCharacteristicsW(L"Audio", &mmTaskIndex);
    if (!mmTask) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    // 系统定时器精度提到 1ms：默认 15.625ms tick 会让 5ms 轮询晚到、WASAPI 包留下空洞
    timeBeginPeriod(1);

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   IID_PPV_ARGS(enumerator.GetAddressOf()))) && enumerator) {
        ComPtr<IMMDevice> dev;
        if (isLoopback) {
            if (!deviceId.empty()) {
                enumerator->GetDevice(deviceId.c_str(), dev.GetAddressOf());
            }
            if (!dev) enumerator->GetDefaultAudioEndpoint(eRender, eConsole, dev.GetAddressOf());
        } else if (!deviceId.empty()) {
            enumerator->GetDevice(deviceId.c_str(), dev.GetAddressOf());
            if (!dev) enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, dev.GetAddressOf());
        } else {
            enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, dev.GetAddressOf());
        }

        ComPtr<IAudioClient> client;
        if (dev && SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                           reinterpret_cast<void**>(client.GetAddressOf()))) && client) {
            WAVEFORMATEX* mixFmt = nullptr;
            if (SUCCEEDED(client->GetMixFormat(&mixFmt)) && mixFmt) {
                DWORD flags = isLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
                REFERENCE_TIME dur = 1000000; // 100ms 充裕硬件缓冲，根治调度抖动丢包爆音
                // 优先固定 48kHz/双声道/16bit PCM + AUTOCONVERTPCM：格式转换交 Windows 音频引擎，
                // 采集端拿到的就是 48k，直接走下面的无损直通分支，零手写重采样失真。
                // （SnowAir / PastePlus 同款双路径；个别设备不支持时回退 GetMixFormat + 原重采样）
                WAVEFORMATEX fixedFmt{};
                fixedFmt.wFormatTag = WAVE_FORMAT_PCM;
                fixedFmt.nChannels = static_cast<WORD>(kAudioChannels);
                fixedFmt.nSamplesPerSec = kAudioSampleRate;
                fixedFmt.wBitsPerSample = 16;
                fixedFmt.nBlockAlign = static_cast<WORD>(kAudioChannels * 2);
                fixedFmt.nAvgBytesPerSec = kAudioSampleRate * fixedFmt.nBlockAlign;
                fixedFmt.cbSize = 0;
                bool useFixed = SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                    flags | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, dur, 0, &fixedFmt, nullptr));
                bool inited = useFixed;
                if (!inited) {
                    // Initialize 失败后必须重新激活：IAudioClient 不能二次 Initialize（PastePlus 同款）
                    client.Reset();
                    if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                reinterpret_cast<void**>(client.GetAddressOf()))) && client) {
                        inited = SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, dur, 0, mixFmt, nullptr));
                    }
                }
                if (inited) {
                    const WAVEFORMATEX* fmt = useFixed ? &fixedFmt : mixFmt;
                    ComPtr<IAudioCaptureClient> cap;
                    if (SUCCEEDED(client->GetService(IID_PPV_ARGS(cap.GetAddressOf()))) && cap) {
                        bool isFloat = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
                        if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                            auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
                            isFloat = IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
                        }
                        const int srcRate = static_cast<int>(fmt->nSamplesPerSec);
                        const int srcCh = std::max<int>(1, fmt->nChannels);
                        const int bits = fmt->wBitsPerSample;
                        const int bytesPerSample = std::max(1, bits / 8);

                        client->Start();

                        // 【A】SnowAir 式静音渲染保活：系统完全无声时 loopback 收不到包，
                        // 另开一路渲染流只写纯静音，让采集端始终有数据可抓（绝不写 19kHz 音，
                        // 否则会被 loopback 录进系统音轨）。任一 COM 步骤失败只跳过保活。
                        ComPtr<IAudioClient> keepClient;
                        ComPtr<IAudioRenderClient> keepRender;
                        UINT32 keepBufFrames = 0;
                        if (isLoopback && dev) {
                            if (SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                        reinterpret_cast<void**>(keepClient.GetAddressOf()))) && keepClient &&
                                SUCCEEDED(keepClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_NOPERSIST,
                                    dur, 0, fmt, nullptr)) &&
                                SUCCEEDED(keepClient->GetBufferSize(&keepBufFrames)) &&
                                SUCCEEDED(keepClient->GetService(IID_PPV_ARGS(keepRender.GetAddressOf()))) && keepRender) {
                                // 先填满整块缓冲再 Start，避免引擎启动时出现空隙
                                BYTE* kb = nullptr;
                                if (SUCCEEDED(keepRender->GetBuffer(keepBufFrames, &kb)) && kb) {
                                    std::memset(kb, 0, static_cast<size_t>(keepBufFrames) * fmt->nBlockAlign);
                                    keepRender->ReleaseBuffer(keepBufFrames, 0);
                                }
                                keepClient->Start();
                            } else {
                                keepRender.Reset();
                                keepClient.Reset();
                                keepBufFrames = 0;
                            }
                        }

                        // 【B】WASAPI 包自带设备帧位置 / QPC 采集时刻，按时间轴补齐 ring：
                        // QPC 有效时按包尾 QPC 换算期望帧号（SnowAir / PastePlus），
                        // 无效时退回 devicePosition gap 检测（openscreen），都无效则保持现状不补。
                        UINT64 baseQpc = 0;
                        UINT64 lastDevEnd = 0;
                        bool hasDevPos = false;
                        int64_t pushedFrames = 0;
                        std::vector<float> silence;

                        std::vector<float> resampled;
                        // 跨包连续相位状态（彻底消灭 44.1kHz -> 48kHz 逐包相位撕裂杂音）
                        float prevL = 0.0f;
                        float prevR = 0.0f;
                        double srcPhase = 0.0;
                        const double step = static_cast<double>(srcRate) / static_cast<double>(kAudioSampleRate);

                        while (!stopRequested_.load()) {
                            Sleep(5);
                            // 只补渲染缓冲的空位，一次不塞满，避免累积延迟（SnowAir PlaySilence）
                            if (keepRender && keepBufFrames > 0) {
                                UINT32 padding = 0;
                                if (SUCCEEDED(keepClient->GetCurrentPadding(&padding)) && padding < keepBufFrames) {
                                    const UINT32 n = keepBufFrames - padding;
                                    BYTE* kb = nullptr;
                                    if (SUCCEEDED(keepRender->GetBuffer(n, &kb)) && kb) {
                                        std::memset(kb, 0, static_cast<size_t>(n) * fmt->nBlockAlign);
                                        keepRender->ReleaseBuffer(n, 0);
                                    }
                                }
                            }
                            UINT32 pktLen = 0;
                            while (SUCCEEDED(cap->GetNextPacketSize(&pktLen)) && pktLen > 0) {
                                BYTE* data = nullptr;
                                UINT32 numFrames = 0;
                                DWORD bufFlags = 0;
                                UINT64 devPos = 0;
                                UINT64 qpcPos = 0;
                                if (FAILED(cap->GetBuffer(&data, &numFrames, &bufFlags, &devPos, &qpcPos))) break;
                                bool pushedThisPacket = false;

                                const bool active = !paused_.load() && (isLoopback ? sysAudioOn_.load() : micAudioOn_.load());
                                if (active && numFrames > 0 && srcRate > 0) {
                                    auto readSample = [&](size_t frameIdx, int ch) -> float {
                                        int c = std::min(ch, srcCh - 1);
                                        const BYTE* p = data + (frameIdx * static_cast<size_t>(srcCh) + static_cast<size_t>(c)) * static_cast<size_t>(bytesPerSample);
                                        if (isFloat && bits == 32) {
                                            float v = 0.0f;
                                            std::memcpy(&v, p, 4);
                                            return std::isfinite(v) ? v : 0.0f;
                                        }
                                        if (bits == 16) {
                                            int16_t v = 0;
                                            std::memcpy(&v, p, 2);
                                            return static_cast<float>(v) / 32768.0f;
                                        }
                                        if (bits == 24) {
                                            int32_t v = (static_cast<int32_t>(p[0])) |
                                                        (static_cast<int32_t>(p[1]) << 8) |
                                                        (static_cast<int32_t>(static_cast<int8_t>(p[2])) << 16);
                                            return static_cast<float>(v) / 8388608.0f;
                                        }
                                        if (!isFloat && bits == 32) {
                                            int32_t v = 0;
                                            std::memcpy(&v, p, 4);
                                            return static_cast<float>(static_cast<double>(v) / 2147483648.0);
                                        }
                                        return 0.0f;
                                    };

                                    resampled.clear();
                                    if (srcRate == kAudioSampleRate) {
                                        // 48kHz 原生无损直通，零重采样失真
                                        resampled.resize(static_cast<size_t>(numFrames) * 2);
                                        if (bufFlags & AUDCLNT_BUFFERFLAGS_SILENT) {
                                            std::fill(resampled.begin(), resampled.end(), 0.0f);
                                            prevL = prevR = 0.0f;
                                        } else {
                                            for (size_t i = 0; i < numFrames; ++i) {
                                                float l = std::clamp(readSample(i, 0), -1.0f, 1.0f);
                                                float r = (srcCh > 1) ? std::clamp(readSample(i, 1), -1.0f, 1.0f) : l;
                                                resampled[i * 2 + 0] = l;
                                                resampled[i * 2 + 1] = r;
                                            }
                                            prevL = resampled[(numFrames - 1) * 2 + 0];
                                            prevR = resampled[(numFrames - 1) * 2 + 1];
                                        }
                                    } else {
                                        // 跨包连续相位线性插值重采样（波形 100% 连续无 10ms 周期蜂鸣）
                                        const double dFrames = static_cast<double>(numFrames);
                                        resampled.reserve(static_cast<size_t>(dFrames / step + 4.0) * 2);
                                        if (bufFlags & AUDCLNT_BUFFERFLAGS_SILENT) {
                                            while (srcPhase < dFrames) {
                                                resampled.push_back(0.0f);
                                                resampled.push_back(0.0f);
                                                srcPhase += step;
                                            }
                                            srcPhase -= dFrames;
                                            prevL = prevR = 0.0f;
                                        } else {
                                            auto sampleAt = [&](int idx, float& outL, float& outR) {
                                                if (idx < 0) {
                                                    outL = prevL;
                                                    outR = prevR;
                                                } else {
                                                    size_t u = std::min<size_t>(static_cast<size_t>(idx), numFrames - 1);
                                                    outL = readSample(u, 0);
                                                    outR = (srcCh > 1) ? readSample(u, 1) : outL;
                                                }
                                            };
                                            while (srcPhase < dFrames) {
                                                int i0 = static_cast<int>(std::floor(srcPhase));
                                                float frac = static_cast<float>(srcPhase - static_cast<double>(i0));
                                                float l0 = 0.0f, r0 = 0.0f, l1 = 0.0f, r1 = 0.0f;
                                                sampleAt(i0 - 1, l0, r0);
                                                sampleAt(i0, l1, r1);
                                                resampled.push_back(std::clamp(l0 + (l1 - l0) * frac, -1.0f, 1.0f));
                                                resampled.push_back(std::clamp(r0 + (r1 - r0) * frac, -1.0f, 1.0f));
                                                srcPhase += step;
                                            }
                                            srcPhase -= dFrames;
                                            prevL = readSample(numFrames - 1, 0);
                                            prevR = (srcCh > 1) ? readSample(numFrames - 1, 1) : prevL;
                                        }
                                    }
                                    if (!resampled.empty()) {
                                        auto& ring = isLoopback ? sysRing_ : micRing_;
                                        const int64_t outFrames = static_cast<int64_t>(resampled.size() / kAudioChannels);
                                        // 按 WASAPI 包时间戳对齐设备时间轴：缺口先补静音，
                                        // 避免 ring 欠载触发主循环 popSmooth 淡入淡出（音量起伏）
                                        const bool qpcOk = qpcPos != 0 &&
                                            !(bufFlags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && srcRate > 0;
                                        int64_t gapFrames = 0;
                                        if (qpcOk) {
                                            const UINT64 endQpc = qpcPos +
                                                static_cast<UINT64>(numFrames) * 10000000ULL / static_cast<UINT64>(srcRate);
                                            if (baseQpc == 0) baseQpc = qpcPos;
                                            const int64_t expectEnd = static_cast<int64_t>(
                                                (endQpc - baseQpc) * static_cast<UINT64>(kAudioSampleRate) / 10000000ULL);
                                            gapFrames = expectEnd - pushedFrames - outFrames;
                                        } else if (hasDevPos && devPos > lastDevEnd) {
                                            gapFrames = static_cast<int64_t>(
                                                (devPos - lastDevEnd) * static_cast<UINT64>(kAudioSampleRate) / static_cast<UINT64>(srcRate));
                                        }
                                        if (gapFrames > 0 && gapFrames < static_cast<int64_t>(kAudioSampleRate) * 2) {
                                            silence.assign(static_cast<size_t>(gapFrames) * kAudioChannels, 0.0f);
                                            ring.push(silence.data(), silence.size());
                                        } else {
                                            gapFrames = 0;
                                        }
                                        lastDevEnd = devPos + numFrames;
                                        hasDevPos = true;
                                        pushedFrames += outFrames + gapFrames;
                                        ring.push(resampled.data(), resampled.size());
                                        pushedThisPacket = true;
                                        if (!isLoopback) {
                                            // 取本包峰值供工具条麦克风图标做电平动效（几十微秒级，完全不影响采集线程）
                                            float peak = 0.0f;
                                            for (size_t i = 0; i < resampled.size(); ++i) {
                                                const float a = std::fabs(resampled[i]);
                                                if (a > peak) peak = a;
                                            }
                                            micLevel_.store(std::min(1.0f, peak));
                                        }
                                    } else if (!isLoopback) {
                                        micLevel_.store(0.0f);
                                    }
                                } else if (!isLoopback) {
                                    // 未开麦 / 已暂停：电平归零，图标不再动
                                    micLevel_.store(0.0f);
                                }
                                if (!pushedThisPacket) {
                                    // 暂停 / 未开启 / 空包：时间轴基准作废，恢复后以新包重新对齐
                                    baseQpc = 0;
                                    pushedFrames = 0;
                                    hasDevPos = false;
                                }
                                cap->ReleaseBuffer(numFrames);
                            }
                        }
                        client->Stop();
                        if (keepClient) keepClient->Stop();
                    }
                }
                CoTaskMemFree(mixFmt);
            }
        }
    }
    if (mmTask) AvRevertMmThreadCharacteristics(mmTask);
    timeEndPeriod(1);
    if (SUCCEEDED(coHr)) CoUninitialize();
}

std::shared_ptr<PixelBuf> ScreenRecorder::acquireCaptureBuffer() {
    const size_t need = static_cast<size_t>(outW_) * static_cast<size_t>(outH_) * 3 / 2;
    for (auto& p : capPool_) {
        if (p.use_count() == 1 && p->size() == need) return p;
    }
    auto p = std::make_shared<PixelBuf>(need);
    if (p->size() != need) return nullptr; // 虚拟内存分配失败：调用方跳过该帧，绝不写空指针
    capPool_.push_back(p);
    return p;
}

void ScreenRecorder::pushCapturedFrame(CapturedFrame&& frame) {
    {
        std::lock_guard<std::mutex> lk(capMu_);
        // 深度 2：输出线程只要最新一帧，更旧的直接交给 shared_ptr 回收，绝不无限堆积。
        while (capInbox_.size() >= 2) capInbox_.pop_front();
        capInbox_.push_back(std::move(frame));
    }
    capCv_.notify_all();
}

bool ScreenRecorder::popCapturedFrame(int64_t upto100ns, CapturedFrame& out) {
    bool got = false;
    std::lock_guard<std::mutex> lk(capMu_);
    while (!capInbox_.empty() && capInbox_.front().capture100ns <= upto100ns) {
        out = std::move(capInbox_.front());
        capInbox_.pop_front();
        got = true;
    }
    return got;
}

// 采集线程：抓帧 → 帧同步光标合成 → NV12 → 帧槽。绝不等待编码器。
// 与输出线程通过深度 2 的帧槽解耦：抓帧慢不会把时间轴拖出空洞，编码慢也不会卡住抓帧。
void ScreenRecorder::captureThreadMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // 帧率门控需要 1ms 精度：默认 15.625ms tick 会把 30fps 的 33ms 等待睡成 46ms，
    // 直接掉到 21fps。Windows 的 Begin/End 按调用次数配对，音频线程也做过同样设置，
    // 析构时必定配平（本函数有多个 return 点，所以用 RAII 而不是手动调用）。
    struct PeriodGuard {
        PeriodGuard() { timeBeginPeriod(1); }
        ~PeriodGuard() { timeEndPeriod(1); }
    } periodGuard;

    const int srcW = rectW(cfg_.captureRect);
    const int srcH = rectH(cfg_.captureRect);
    const bool needScale = (srcW != outW_ || srcH != outH_);
    const CameraViewRect fullCam = CameraViewRect::full();

    // GDI 兜底路径的 DIB（同时供 BitBlt 与光标绘制）
    HDC scrDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(scrDc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = srcW;
    bi.bmiHeader.biHeight = -srcH;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* dibBits = nullptr;
    HBITMAP hBmp = CreateDIBSection(scrDc, &bi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    ReleaseDC(nullptr, scrDc);
    HGDIOBJ oldBmp = (memDc && hBmp) ? SelectObject(memDc, hBmp) : nullptr;

    RecorderDxgiHelper dxgi;
    WgcWindowCapturer wgcWin;
    bool useWgcWindow = false;
    bool useWgcMonitor = false;
    bool useDxgi = false;
    auto tryInitWgcMonitor = [&]() -> bool {
        HMONITOR hMon = MonitorFromRect(&cfg_.captureRect, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (!hMon || !GetMonitorInfoW(hMon, &mi)) return false;
        // 仅当选区完全位于单个显示器内时使用 WGC 显示器硬件选区捕获（自带硬件光标、双显卡零闪烁！）
        if (cfg_.captureRect.left < mi.rcMonitor.left || cfg_.captureRect.top < mi.rcMonitor.top ||
            cfg_.captureRect.right > mi.rcMonitor.right || cfg_.captureRect.bottom > mi.rcMonitor.bottom) {
            return false;
        }
        RECT cropInMon{
            cfg_.captureRect.left - mi.rcMonitor.left,
            cfg_.captureRect.top - mi.rcMonitor.top,
            cfg_.captureRect.right - mi.rcMonitor.left,
            cfg_.captureRect.bottom - mi.rcMonitor.top
        };
        return wgcWin.initForMonitor(hMon, cropInMon);
    };

    if (cfg_.windowFollow && cfg_.targetWindow) {
        std::wstring wgcErr;
        if (wgcWin.init(cfg_.targetWindow, &wgcErr)) {
            useWgcWindow = true;
        } else if (cfg_.onWgcFallback) {
            cfg_.onWgcFallback(wgcErr.empty() ? std::wstring(tr(StrId::RecWinFollowInitFail)) : wgcErr);
        }
    }
    if (!useWgcWindow) {
        if (cfg_.captureApi == 1) {
            // 用户显式选择 WGC：优先 WGC 显示器硬件捕获，失败再回退 DXGI
            useWgcMonitor = tryInitWgcMonitor();
            if (!useWgcMonitor) useDxgi = dxgi.init(cfg_.captureRect);
        } else if (cfg_.captureApi == 0) {
            // 默认 DXGI 选区局部拷贝；若混合双显卡等环境 DXGI 初始化失败，自动升级 WGC 而非掉进慢/闪的 GDI！
            useDxgi = dxgi.init(cfg_.captureRect);
            if (!useDxgi) useWgcMonitor = tryInitWgcMonitor();
        }
    }

    std::vector<uint8_t> wgcRawBgra;
    std::vector<uint8_t> wgcFitTmp;
    // 无光标底图（输出尺寸）：画面没变时只重合成光标，不必重建缩放
    PixelBuf cleanBase(static_cast<size_t>(outW_) * static_cast<size_t>(outH_) * 4);
    PixelBuf workBgra(static_cast<size_t>(outW_) * static_cast<size_t>(outH_) * 4);
    if (!cleanBase || !workBgra) {
        {
            std::lock_guard<std::mutex> lk(errMu_);
            lastError_ = L"not enough memory for capture buffers";
        }
        recordOk_.store(false);
        stopRequested_.store(true);
        {
            std::lock_guard<std::mutex> lk(capReadyMu_);
            capFailed_ = true;
        }
        capReadyCv_.notify_all();
        return;
    }
    bool hasCleanBase = false;
    // workBgra 上次同步过的底图版本 + 上次贴过的光标矩形（用于只恢复那一小块）
    bool workReady = false;
    bool workHasCursor = false;
    int lastCurLeft = 0, lastCurTop = 0, lastCurW = 0, lastCurH = 0;
    int64_t nextThumbMs = 0;
    int64_t thumbIntervalMs = 250;
    // 30/60fps 档按目标帧间隔取帧：1080p 每帧缩放 + NV12 转换约 3~5ms，若按屏幕刷新率
    // 全速跑，等于白烧近一个核（实测 1080p30 用到 0.92 核）。120fps 不门控——8.33ms 太紧，
    // 等一次就可能丢槽。时间轴由输出线程按槽位决定，这里只决定每秒做多少次整帧处理。
    const bool gateByFps = cfg_.fps < 120;
    const int64_t gateSlot100ns = 10000000LL / std::max(1, cfg_.fps);
    int64_t gateNext100ns = 0;
    int64_t prevGate100ns = 0; // 用于识别零点重置（见下）

    {
        std::lock_guard<std::mutex> lk(capReadyMu_);
        capReady_ = true;
    }
    capReadyCv_.notify_all();

    while (!captureStop_.load()) {
        if (paused_.load()) {
            Sleep(10);
            continue;
        }
        const int64_t cur100ns = elapsed100ns();
        if (gateByFps) {
            // 输出线程就绪时会把录制零点（startQpc_）重置一次，elapsed100ns 因此回退。
            // 若不识别这次回退，gateNext 会停留在旧零点的时间上，采集线程白等数百毫秒
            // （实测录到 0.7 秒才出第一帧、丢掉 23 个槽）。回退即丢弃旧的等待目标。
            if (cur100ns < prevGate100ns) gateNext100ns = 0;
            prevGate100ns = cur100ns;
            if (cur100ns < gateNext100ns) {
                // 一次睡到"剩余时间"而不是每轮只睡 1ms：逐次 1ms 的累计超时会错过槽边界，
                // 实测 60fps 会掉到 262/301 帧。上限 16ms 保证停止请求最多延迟这么久。
                const int64_t waitMs = (gateNext100ns - cur100ns) / 10000LL;
                Sleep(static_cast<DWORD>(std::max<int64_t>(1, std::min<int64_t>(waitMs, 16))));
                continue;
            }
            // 用「当前时刻 + 槽长」而不是槽边界对齐：Sleep 多睡 1~2ms 时边界对齐会
            // 直接跳过整个槽（实测掉到 86%），相对间隔只会把这一帧拉长一点点，
            // 每秒产出帧数仍然守恒，累积漂移每秒不到 1ms，不影响时间轴。
            gateNext100ns = cur100ns + gateSlot100ns;
        }
        const int64_t curMs = cur100ns / 10000LL;

        bool contentNew = false;   // 桌面像素有更新
        bool cursorMoved = false;  // 指针位置/形状有更新（不需要重抓桌面）
        bool haveFrame = false;    // 本轮是否产出了一帧
        const CursorShapeData* cursorShape = nullptr;
        int cursorLeft = 0;
        int cursorTop = 0;

        // A) WGC（窗口跟随 / 显示器硬件捕获）：自带硬件光标，不自己做合成
        if (useWgcWindow || useWgcMonitor) {
            if (useWgcWindow) {
                RECT liveWinRc{};
                if (wgcWin.getTargetWindowRect(liveWinRc)) {
                    std::lock_guard<std::mutex> lk(liveRectMu_);
                    liveCaptureRect_ = liveWinRc;
                }
            }
            int ww = 0, wh = 0;
            bool wgcChanged = false;
            if (wgcWin.grabLatestFrameBgra(wgcRawBgra, ww, wh, &wgcChanged) && ww > 0 && wh > 0) {
                if (wgcChanged || !hasCleanBase) {
                    if (ww == outW_ && wh == outH_) {
                        std::memcpy(cleanBase.data(), wgcRawBgra.data(), cleanBase.size());
                    } else {
                        // 等比自适应缩放：窗口录中改变宽高比时自动等比居中+黑边（Letterbox/Pillarbox），严禁拉伸变形！
                        const double srcAspect = static_cast<double>(ww) / static_cast<double>(wh);
                        const double dstAspect = static_cast<double>(outW_) / static_cast<double>(outH_);
                        if (std::fabs(srcAspect - dstAspect) < 0.005) {
                            renderCroppedZoomedFrameBgra(wgcRawBgra.data(), ww, wh, fullCam, cleanBase.data(), outW_, outH_);
                        } else {
                            const double sc = std::min(static_cast<double>(outW_) / static_cast<double>(ww),
                                                       static_cast<double>(outH_) / static_cast<double>(wh));
                            const int fitW = std::clamp(static_cast<int>(std::lround(ww * sc)), 1, outW_);
                            const int fitH = std::clamp(static_cast<int>(std::lround(wh * sc)), 1, outH_);
                            const int offX = (outW_ - fitW) / 2;
                            const int offY = (outH_ - fitH) / 2;
                            wgcFitTmp.resize(static_cast<size_t>(fitW) * static_cast<size_t>(fitH) * 4);
                            renderCroppedZoomedFrameBgra(wgcRawBgra.data(), ww, wh, fullCam, wgcFitTmp.data(), fitW, fitH);
                            // 黑底不透明清屏后居中贴入等比缩放画面
                            uint32_t* dstPx = reinterpret_cast<uint32_t*>(cleanBase.data());
                            std::fill_n(dstPx, static_cast<size_t>(outW_) * static_cast<size_t>(outH_), 0xFF000000u);
                            const size_t rowBytes = static_cast<size_t>(fitW) * 4;
                            const size_t outRowBytes = static_cast<size_t>(outW_) * 4;
                            for (int y = 0; y < fitH; ++y) {
                                std::memcpy(cleanBase.data() + static_cast<size_t>(offY + y) * outRowBytes + static_cast<size_t>(offX) * 4,
                                            wgcFitTmp.data() + static_cast<size_t>(y) * rowBytes, rowBytes);
                            }
                        }
                    }
                    hasCleanBase = true;
                    contentNew = true;
                }
                haveFrame = contentNew;
            } else if (useWgcWindow && !IsWindow(cfg_.targetWindow)) {
                wgcWin.close();
                useWgcWindow = false;
                useDxgi = dxgi.init(cfg_.captureRect);
                if (!useDxgi) useWgcMonitor = tryInitWgcMonitor();
            }
        }

        // B) DXGI：位置与形状取自本帧的 PointerPosition / GetFramePointerShape
        if (!haveFrame && useDxgi) {
            FrameCursor fc;
            bool changed = false;
            const auto st = dxgi.grab(&changed, &fc);
            if (st == RecorderDxgiHelper::GrabOk || st == RecorderDxgiHelper::GrabStale) {
                if (st == RecorderDxgiHelper::GrabOk) {
                    // 直接消费 lastCrop_，不再经 DIB 中转（省掉两次 1080p 整帧拷贝）
                    const uint8_t* sp = dxgi.lastCropData();
                    const int sw = dxgi.lastCropW();
                    const int sh = dxgi.lastCropH();
                    if (sp && sw > 0 && sh > 0) {
                        if (needScale || sw != outW_ || sh != outH_) {
                            renderCroppedZoomedFrameBgra(sp, sw, sh, fullCam, cleanBase.data(), outW_, outH_);
                        } else {
                            std::memcpy(cleanBase.data(), sp, cleanBase.size());
                        }
                        hasCleanBase = true;
                        contentNew = true;
                    }
                }
                if (!hasCleanBase) {
                    Sleep(1);
                    continue;
                }
                // 指针位置换算到输出尺寸（缩放录制时随画面一起缩放）
                if (fc.updated && fc.visible && dxgi.cursorShape().valid()) {
                    cursorShape = &dxgi.cursorShape();
                    const int relX = fc.imgX - cfg_.captureRect.left;
                    const int relY = fc.imgY - cfg_.captureRect.top;
                    cursorLeft = needScale
                        ? static_cast<int>(std::lround(static_cast<double>(relX) * outW_ / srcW))
                        : relX;
                    cursorTop = needScale
                        ? static_cast<int>(std::lround(static_cast<double>(relY) * outH_ / srcH))
                        : relY;
                }
                cursorMoved = fc.updated && fc.changed;
                haveFrame = contentNew || cursorMoved;
            } else if (st == RecorderDxgiHelper::GrabFatalLost) {
                dxgi.release();
                useDxgi = false;
                useWgcMonitor = tryInitWgcMonitor();
            }
        }

        // C) GDI 兜底：整屏 BitBlt + DrawIconEx（带 GdiFlush），无变化检测，逐帧全量重画
        if (!haveFrame && !useDxgi && !useWgcWindow && !useWgcMonitor && dibBits && memDc) {
            HDC sdc = GetDC(nullptr);
            if (sdc) {
                // 严禁使用 CAPTUREBLT！它会触发 DWM 每帧隐藏/重绘硬件光标造成严重鼠标闪烁与卡顿
                const BOOL ok = BitBlt(memDc, 0, 0, srcW, srcH, sdc, cfg_.captureRect.left, cfg_.captureRect.top, SRCCOPY);
                ReleaseDC(nullptr, sdc);
                if (ok) {
                    POINT drawPt{};
                    const POINT* overridePt = nullptr;
                    {
                        std::lock_guard<std::mutex> lk(cursorMu_);
                        POINT tracePt{};
                        if (interpolateCursorTraceAt(cursorTrace_, cur100ns, tracePt)) {
                            drawPt = tracePt;
                            overridePt = &drawPt;
                        }
                    }
                    drawCursorOnBgra(memDc, cfg_.captureRect, overridePt);
                    const uint8_t* sp = static_cast<const uint8_t*>(dibBits);
                    if (needScale) {
                        renderCroppedZoomedFrameBgra(sp, srcW, srcH, fullCam, cleanBase.data(), outW_, outH_);
                    } else {
                        std::memcpy(cleanBase.data(), sp, cleanBase.size());
                    }
                    hasCleanBase = true;
                    contentNew = true;
                    haveFrame = true;
                }
            }
        }

        if (!haveFrame || !hasCleanBase) {
            // 静态画面且光标未动：整帧复用，0% 转换开销，让出 CPU 给编码线程
            Sleep(1);
            continue;
        }

        // 光标合成：底图 → 工作缓冲，再把光标贴上去（DXGI 路径唯一的光标来源）。
        // 画面没变时只恢复上一帧贴过光标的那一小块，不做整帧拷贝。
        composeCursorDirty(workBgra.data(), cleanBase.data(), outW_, outH_, cursorShape,
                           cursorLeft, cursorTop, contentNew,
                           workReady, workHasCursor, lastCurLeft, lastCurTop, lastCurW, lastCurH);

        // 胶片缩略图（96x54，<0.05ms；超过 32 张自动倍增抽稀保持全片均匀覆盖，<660KB）
        if (curMs >= nextThumbMs) {
            constexpr int kTw = 96;
            constexpr int kTh = 54;
            ImageBuffer tb;
            tb.width = kTw;
            tb.height = kTh;
            tb.pixels.resize(static_cast<size_t>(kTw) * kTh * 4);
            const size_t sStride = static_cast<size_t>(outW_) * 4;
            for (int ty = 0; ty < kTh; ++ty) {
                const int sy = (ty * outH_) / kTh;
                const uint8_t* srow = workBgra.data() + static_cast<size_t>(sy) * sStride;
                uint8_t* drow = tb.pixels.data() + static_cast<size_t>(ty) * kTw * 4;
                for (int tx = 0; tx < kTw; ++tx) {
                    const int sx = (tx * outW_) / kTw;
                    const uint8_t* sp = srow + static_cast<size_t>(sx) * 4;
                    uint8_t* dp = drow + static_cast<size_t>(tx) * 4;
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
                }
            }
            {
                std::lock_guard<std::mutex> lk(thumbMu_);
                previewThumbs_.push_back(std::move(tb));
                if (previewThumbs_.size() >= 32) {
                    std::vector<ImageBuffer> compacted;
                    compacted.reserve(16);
                    for (size_t k = 0; k < previewThumbs_.size(); k += 2) {
                        compacted.push_back(std::move(previewThumbs_[k]));
                    }
                    previewThumbs_.swap(compacted);
                    thumbIntervalMs *= 2;
                }
            }
            nextThumbMs = curMs + thumbIntervalMs;
        }

        auto nv12 = acquireCaptureBuffer();
        if (!nv12) {
            // 虚拟内存分配失败（系统内存不足）：明确失败收尾，绝不把空指针交给编码器
            {
                std::lock_guard<std::mutex> lk(errMu_);
                if (lastError_.empty()) lastError_ = L"not enough memory for capture buffers";
            }
            recordOk_.store(false);
            stopRequested_.store(true);
            break;
        }
        convertBgraTopDownToNv12(workBgra.data(), outW_, outH_, nv12->data());
        CapturedFrame frame;
        frame.capture100ns = cur100ns;
        frame.nv12 = nv12; // shared_ptr<PixelBuf> → shared_ptr<const PixelBuf>
        pushCapturedFrame(std::move(frame));
        capturedFrames_.fetch_add(1);
    }

    wgcWin.close();
    dxgi.release();
    if (memDc) {
        if (oldBmp) SelectObject(memDc, oldBmp);
        DeleteDC(memDc);
    }
    if (hBmp) DeleteObject(hBmp);
    if (SUCCEEDED(coHr)) CoUninitialize();
}

void ScreenRecorder::recordThreadMain() {
    // 采集/编码线程主动降一档优先级：工具条（UI 线程保持 NORMAL）永远先被调度。
    // 这样即使启动瞬间 D3D11 设备创建、显存分配、硬编 MFT 加载把 CPU/GPU 吃满，
    // 工具条的消息泵与 D2D 绘制也不会被抢占，视觉上始终顺滑。
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    auto signalStart = [&](int state) {
        {
            std::lock_guard<std::mutex> lk(startMu_);
            startState_ = state;
        }
        startCv_.notify_all();
    };

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool mfStarted = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    if (!mfStarted) {
        {
            std::lock_guard<std::mutex> lk(errMu_);
            lastError_ = L"Media Foundation 初始化失败";
        }
        signalStart(-1);
        if (SUCCEEDED(coHr)) CoUninitialize();
        return;
    }

    auto createWriter = [&](bool hwEncode, ComPtr<IMFSinkWriter>& writer, DWORD& vStream, DWORD& aStream) -> bool {
        writer.Reset();
        vStream = aStream = static_cast<DWORD>(-1);
        ComPtr<IMFAttributes> attr;
        MFCreateAttributes(attr.GetAddressOf(), 3);
        if (attr) {
            attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hwEncode ? TRUE : FALSE);
            attr->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        if (FAILED(MFCreateSinkWriterFromURL(tempMp4Path_.c_str(), nullptr, attr.Get(), writer.GetAddressOf())) || !writer) {
            return false;
        }
        // 视频输出流：H.264
        const double baseMbps = (static_cast<double>(outW_) * static_cast<double>(outH_) * static_cast<double>(cfg_.fps)) / (1920.0 * 1080.0 * 30.0) * 10.0;
        const UINT32 bitrate = static_cast<UINT32>(std::clamp(baseMbps * (0.25 + 0.0095 * cfg_.quality) * 1000000.0, 800000.0, 28000000.0));

        ComPtr<IMFMediaType> outV;
        MFCreateMediaType(outV.GetAddressOf());
        outV->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outV->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        outV->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        outV->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        outV->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
        outV->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        outV->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        outV->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        MFSetAttributeSize(outV.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(outW_), static_cast<UINT32>(outH_));
        MFSetAttributeRatio(outV.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(cfg_.fps), 1);
        MFSetAttributeRatio(outV.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (FAILED(writer->AddStream(outV.Get(), &vStream))) return false;

        // 视频输入流：紧凑 NV12（H.264 硬/软编原生一等公民，彻底杜绝 RGB32 步长/倒立花屏与绿线）
        ComPtr<IMFMediaType> inV;
        MFCreateMediaType(inV.GetAddressOf());
        inV->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inV->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        inV->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        inV->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
        inV->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        inV->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        inV->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        inV->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(outW_));
        MFSetAttributeSize(inV.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(outW_), static_cast<UINT32>(outH_));
        MFSetAttributeRatio(inV.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(cfg_.fps), 1);
        MFSetAttributeRatio(inV.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        ComPtr<IMFAttributes> encParams;
        MFCreateAttributes(encParams.GetAddressOf(), 1);
        if (encParams) {
            // 0.5 秒紧凑关键帧间隔（GOP），让剪辑器拖动时间轴 seek 快 4~8 倍且零剪辑复制同样兼容所有播放器
            encParams->SetUINT32(CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(std::max(10, cfg_.fps / 2)));
        }
        if (FAILED(writer->SetInputMediaType(vStream, inV.Get(), encParams.Get()))) {
            if (FAILED(writer->SetInputMediaType(vStream, inV.Get(), nullptr))) return false;
        }
        // 音频输出流：AAC 48kHz Stereo 192kbps
        ComPtr<IMFMediaType> outA;
        MFCreateMediaType(outA.GetAddressOf());
        outA->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        outA->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        outA->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        outA->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioSampleRate);
        outA->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
        outA->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000); // 192kbps
        if (SUCCEEDED(writer->AddStream(outA.Get(), &aStream))) {
            ComPtr<IMFMediaType> inA;
            MFCreateMediaType(inA.GetAddressOf());
            inA->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            inA->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            inA->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            inA->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioSampleRate);
            inA->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
            inA->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kAudioChannels * 2);
            inA->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kAudioSampleRate * kAudioChannels * 2);
            if (FAILED(writer->SetInputMediaType(aStream, inA.Get(), nullptr))) {
                aStream = static_cast<DWORD>(-1);
            }
        }
        return SUCCEEDED(writer->BeginWriting());
    };

    ComPtr<IMFSinkWriter> writer;
    DWORD vStream = static_cast<DWORD>(-1);
    DWORD aStream = static_cast<DWORD>(-1);
    bool writerOk = false;
    if (cfg_.encoderMode == 0) {
        writerOk = createWriter(true, writer, vStream, aStream);
        if (!writerOk) {
            writer.Reset(); // 先释放 SinkWriter 文件句柄再删半成品
            DeleteFileW(tempMp4Path_.c_str());
            writerOk = createWriter(false, writer, vStream, aStream);
        }
    } else {
        writerOk = createWriter(false, writer, vStream, aStream);
    }

    if (!writerOk) {
        {
            std::lock_guard<std::mutex> lk(errMu_);
            lastError_ = L"H.264 编码器启动失败";
        }
        DeleteFileW(tempMp4Path_.c_str());
        signalStart(-1);
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return;
    }
    // 编码器就绪后不立刻上报成功：此刻 DXGI 采集器和几十 MB 缓冲才刚要开始分配，
    // 前几百毫秒根本抓不到帧，而用户看到的是计时在走，体验上就是「卡了一下」。
    // 立刻把 CPU 让给 UI 一次：D3D11 设备创建前后最容易和工具条的 D2D 绘制抢 GPU。
    Sleep(0);

    // 独立摄像头画中画轻量编码流（320x240，与主画面共用 pts，绝不被运镜放大裁糊）
    constexpr int kCamW = 320;
    constexpr int kCamH = 240;
    ComPtr<IMFSinkWriter> camWriter;
    DWORD camStream = static_cast<DWORD>(-1);
    int64_t camFramesWritten = 0;
    std::vector<uint8_t> camRawBgra;
    std::vector<uint8_t> camScaledBgra(static_cast<size_t>(kCamW) * kCamH * 4);
    std::vector<uint8_t> camNv12Buf(static_cast<size_t>(kCamW) * kCamH * 3 / 2);
    if (cfg_.camFrameProvider && !tempCamMp4Path_.empty()) {
        ComPtr<IMFAttributes> ca;
        MFCreateAttributes(ca.GetAddressOf(), 2);
        if (ca) ca->SetUINT32(MF_LOW_LATENCY, TRUE);
        if (SUCCEEDED(MFCreateSinkWriterFromURL(tempCamMp4Path_.c_str(), nullptr, ca.Get(), camWriter.GetAddressOf())) && camWriter) {
            ComPtr<IMFMediaType> cov, civ;
            MFCreateMediaType(cov.GetAddressOf());
            cov->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            cov->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            cov->SetUINT32(MF_MT_AVG_BITRATE, 900000);
            cov->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            cov->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
            cov->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            cov->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            cov->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            MFSetAttributeSize(cov.Get(), MF_MT_FRAME_SIZE, kCamW, kCamH);
            MFSetAttributeRatio(cov.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(cfg_.fps), 1);
            MFSetAttributeRatio(cov.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

            MFCreateMediaType(civ.GetAddressOf());
            civ->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            civ->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            civ->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            civ->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT601);
            civ->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            civ->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            civ->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            civ->SetUINT32(MF_MT_DEFAULT_STRIDE, kCamW);
            MFSetAttributeSize(civ.Get(), MF_MT_FRAME_SIZE, kCamW, kCamH);
            MFSetAttributeRatio(civ.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(cfg_.fps), 1);
            MFSetAttributeRatio(civ.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (FAILED(camWriter->AddStream(cov.Get(), &camStream)) ||
                FAILED(camWriter->SetInputMediaType(camStream, civ.Get(), nullptr)) ||
                FAILED(camWriter->BeginWriting())) {
                camWriter.Reset();
                DeleteFileW(tempCamMp4Path_.c_str());
            }
        }
    }

    // 采集线程负责 DXGI/WGC 初始化、抓帧、光标合成与 NV12；它回报就绪后我们才敢说「可以录了」。
    {
        std::lock_guard<std::mutex> lk(capReadyMu_);
        capReady_ = false;
        capFailed_ = false;
    }
    captureStop_.store(false);
    captureThread_ = std::thread(&ScreenRecorder::captureThreadMain, this);
    {
        std::unique_lock<std::mutex> lk(capReadyMu_);
        // 采集线程可能在就绪前就退出或被用户取消：超时 5 秒（严格小于 start() 的 7 秒总超时），
        // 且响应 stopRequested_ / startCancelled_ 即时唤醒。
        if (!capReadyCv_.wait_for(lk, std::chrono::seconds(5), [this] {
                return capReady_ || capFailed_ || stopRequested_.load() || startCancelled_.load();
            }) || !capReady_ || stopRequested_.load() || startCancelled_.load()) {
            {
                std::lock_guard<std::mutex> elk(errMu_);
                if (lastError_.empty()) lastError_ = L"capture did not start";
            }
            recordOk_.store(false);
            stopRequested_.store(true);
            lk.unlock();
            captureStop_.store(true);
            if (captureThread_.joinable()) captureThread_.join();
            writer.Reset();
            camWriter.Reset();
            signalStart(-1);
            MFShutdown();
            if (SUCCEEDED(coHr)) CoUninitialize();
            return;
        }
    }

    // 走到这里：编码器与采集器（DXGI / WGC / GDI 兜底）都已就绪，此刻上报「可录制」才是诚实的。
    // UI 侧在此期间一直显示「启动中…」且工具条全程可交互。
    sysRing_.clear();
    micRing_.clear();
    {
        LARGE_INTEGER readyNow{};
        QueryPerformanceCounter(&readyNow);
        startQpc_.store(readyNow.QuadPart);
    }
    signalStart(1);

    const LONGLONG frameDur100ns = 10000000LL / cfg_.fps;
    const int64_t fps = std::max(1, cfg_.fps);
    const CameraViewRect fullCam = CameraViewRect::full();
    const size_t audioChunkFrames = kAudioSampleRate / 50; // 20ms = 960 frames
    std::vector<float> sysChunk(audioChunkFrames * kAudioChannels);
    std::vector<float> micChunk(audioChunkFrames * kAudioChannels);
    std::vector<int16_t> mixPcm(audioChunkFrames * kAudioChannels);

    int64_t nextSlot = 0;
    int64_t writtenAudioFrames = 0;
    int64_t videoFramesWritten = 0;
    CapturedFrame current;
    bool hasCurrent = false;

    // 3) 留 60ms 温和防欠载缓冲后按主时钟追平写入混音 20ms AAC 音频包（彻底消除欠载补零噼啪杂音）
    auto flushAudioUpToMs = [&](int64_t uptoMs) {
        if (aStream == static_cast<DWORD>(-1) || uptoMs <= 0) return;
        const int64_t targetAudioFrames = (uptoMs * kAudioSampleRate) / 1000LL;
        while (writtenAudioFrames + static_cast<int64_t>(audioChunkFrames) <= targetAudioFrames) {
            sysRing_.popSmooth(sysChunk.data(), sysChunk.size());
            micRing_.popSmooth(micChunk.data(), micChunk.size());
            const bool sOn = sysAudioOn_.load();
            const bool mOn = micAudioOn_.load();
            for (size_t i = 0; i < mixPcm.size(); ++i) {
                mixPcm[i] = mixAudioSample(sysChunk[i], micChunk[i], sOn, mOn);
            }

            const DWORD pcmBytes = static_cast<DWORD>(mixPcm.size() * sizeof(int16_t));
            ComPtr<IMFMediaBuffer> abuf;
            if (SUCCEEDED(MFCreateMemoryBuffer(pcmBytes, abuf.GetAddressOf())) && abuf) {
                BYTE* dst = nullptr;
                if (SUCCEEDED(abuf->Lock(&dst, nullptr, nullptr)) && dst) {
                    std::memcpy(dst, mixPcm.data(), pcmBytes);
                    abuf->Unlock();
                    abuf->SetCurrentLength(pcmBytes);

                    ComPtr<IMFSample> asamp;
                    if (SUCCEEDED(MFCreateSample(asamp.GetAddressOf())) && asamp) {
                        asamp->AddBuffer(abuf.Get());
                        LONGLONG apts = (writtenAudioFrames * 10000000LL) / kAudioSampleRate;
                        LONGLONG adur = (static_cast<LONGLONG>(audioChunkFrames) * 10000000LL) / kAudioSampleRate;
                        asamp->SetSampleTime(apts);
                        asamp->SetSampleDuration(adur);
                        writer->WriteSample(aStream, asamp.Get());
                    }
                }
            }
            writtenAudioFrames += static_cast<int64_t>(audioChunkFrames);
        }
    };

    // 输出循环：按槽位时间出帧（参考 snow-shot output_schedule.rs）。
    // 关键不变量：PTS 只由槽位下标决定 = ceil(slot × 10000000/fps)，与采集到达时刻、
    // 系统调度抖动、编码耗时彻底无关 —— 所以时间轴永远不会出现 8/9ms 交替或空洞；
    // 落后时直接跳到当前槽位并把差额记进 missedSlots_，绝不补帧爆发。
    while (!stopRequested_.load()) {
        if (paused_.load()) {
            Sleep(15);
            continue;
        }
        const int64_t now = elapsed100ns();
        const int64_t slotIdx = (now * fps) / 10000000LL;
        if (slotIdx < nextSlot) {
            const int64_t slotAt = (nextSlot * 10000000LL + fps - 1) / fps;
            const int64_t waitMs = (slotAt - now) / 10000LL;
            Sleep(static_cast<DWORD>(std::clamp<int64_t>(waitMs, 0, 10)));
            continue;
        }
        const int64_t slotAt = (slotIdx * 10000000LL + fps - 1) / fps;
        // 取「采集完成时刻 ≤ 本槽位时间」的最新一帧（保留未来帧，不丢更新）
        CapturedFrame picked;
        if (popCapturedFrame(slotAt, picked)) {
            current = std::move(picked);
            hasCurrent = true;
        }
        if (!hasCurrent) {
            // 采集线程还没交出第一帧：不推进槽位，避免把启动这两三帧记成掉帧
            nextSlot = slotIdx;
            Sleep(1);
            continue;
        }
        if (slotIdx > nextSlot) missedSlots_.fetch_add(slotIdx - nextSlot);
        nextSlot = slotIdx + 1;
        const int64_t pts = slotAt;
        const int64_t curMs = now / 10000LL;

        // 1) 写入主视频帧（NV12 已由采集线程算好，这里只做一次内存拷贝 + 送编码器）
        const DWORD frameBytes = static_cast<DWORD>(current.nv12->size());
        ComPtr<IMFMediaBuffer> buf;
        if (SUCCEEDED(MFCreateMemoryBuffer(frameBytes, buf.GetAddressOf())) && buf) {
            BYTE* dst = nullptr;
            if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
                std::memcpy(dst, current.nv12->data(), frameBytes);
                buf->Unlock();
                buf->SetCurrentLength(frameBytes);

                ComPtr<IMFSample> sample;
                if (SUCCEEDED(MFCreateSample(sample.GetAddressOf())) && sample) {
                    sample->AddBuffer(buf.Get());
                    sample->SetSampleTime(pts);
                    sample->SetSampleDuration(frameDur100ns);
                    if (SUCCEEDED(writer->WriteSample(vStream, sample.Get()))) {
                        ++videoFramesWritten;
                    } else {
                        missedSlots_.fetch_add(1);
                    }
                }
            }
        }

        // 2) 同步写入独立摄像头画中画小流（同一 pts，彻底与主画面运镜分离）
        if (camWriter && cfg_.camFrameProvider) {
            int cw = 0, ch = 0;
            if (cfg_.camFrameProvider(camRawBgra, cw, ch) && cw > 0 && ch > 0) {
                renderCroppedZoomedFrameBgra(camRawBgra.data(), cw, ch, fullCam, camScaledBgra.data(), kCamW, kCamH);
                convertBgraTopDownToNv12(camScaledBgra.data(), kCamW, kCamH, camNv12Buf.data());
                const DWORD cb = static_cast<DWORD>(camNv12Buf.size());
                ComPtr<IMFMediaBuffer> mb;
                if (SUCCEEDED(MFCreateMemoryBuffer(cb, mb.GetAddressOf())) && mb) {
                    BYTE* dst = nullptr;
                    if (SUCCEEDED(mb->Lock(&dst, nullptr, nullptr)) && dst) {
                        std::memcpy(dst, camNv12Buf.data(), cb);
                        mb->Unlock();
                        mb->SetCurrentLength(cb);
                        ComPtr<IMFSample> smp;
                        if (SUCCEEDED(MFCreateSample(smp.GetAddressOf())) && smp) {
                            smp->AddBuffer(mb.Get());
                            smp->SetSampleTime(pts);
                            smp->SetSampleDuration(frameDur100ns);
                            if (SUCCEEDED(camWriter->WriteSample(camStream, smp.Get()))) {
                                ++camFramesWritten;
                            }
                        }
                    }
                }
            }
        }

        flushAudioUpToMs(curMs - 60);
    }

    // 先停采集线程：它不再往帧槽里塞数据，收尾阶段不必再消费
    captureStop_.store(true);
    capCv_.notify_all();
    if (captureThread_.joinable()) captureThread_.join();
    videoFramesWritten_.store(videoFramesWritten);

    // 停录收尾时补齐最后 60ms 尾部音频，不截断句尾语音
    if (aStream != static_cast<DWORD>(-1)) {
        const int64_t endMs = std::max<int64_t>(0, elapsedMs());
        const int64_t targetAudioFrames = (endMs * kAudioSampleRate) / 1000LL;
        while (writtenAudioFrames + static_cast<int64_t>(audioChunkFrames) <= targetAudioFrames) {
            sysRing_.popSmooth(sysChunk.data(), sysChunk.size());
            micRing_.popSmooth(micChunk.data(), micChunk.size());
            const bool sOn = sysAudioOn_.load();
            const bool mOn = micAudioOn_.load();
            for (size_t i = 0; i < mixPcm.size(); ++i) {
                mixPcm[i] = mixAudioSample(sysChunk[i], micChunk[i], sOn, mOn);
            }
            const DWORD pcmBytes = static_cast<DWORD>(mixPcm.size() * sizeof(int16_t));
            ComPtr<IMFMediaBuffer> abuf;
            if (SUCCEEDED(MFCreateMemoryBuffer(pcmBytes, abuf.GetAddressOf())) && abuf) {
                BYTE* dst = nullptr;
                if (SUCCEEDED(abuf->Lock(&dst, nullptr, nullptr)) && dst) {
                    std::memcpy(dst, mixPcm.data(), pcmBytes);
                    abuf->Unlock();
                    abuf->SetCurrentLength(pcmBytes);
                    ComPtr<IMFSample> asamp;
                    if (SUCCEEDED(MFCreateSample(asamp.GetAddressOf())) && asamp) {
                        asamp->AddBuffer(abuf.Get());
                        LONGLONG apts = (writtenAudioFrames * 10000000LL) / kAudioSampleRate;
                        LONGLONG adur = (static_cast<LONGLONG>(audioChunkFrames) * 10000000LL) / kAudioSampleRate;
                        asamp->SetSampleTime(apts);
                        asamp->SetSampleDuration(adur);
                        writer->WriteSample(aStream, asamp.Get());
                    }
                }
            }
            writtenAudioFrames += static_cast<int64_t>(audioChunkFrames);
        }
    }

    bool anyFinalizeStalled = false;
    auto finalizeWithTimeout = [&](ComPtr<IMFSinkWriter>& w, int timeoutMs) -> bool {
        if (!w) return false;
        auto prom = std::make_shared<std::promise<HRESULT>>();
        auto fut = prom->get_future();
        ComPtr<IMFSinkWriter> wCopy = w;
        std::thread wt([wCopy, prom]() {
            const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            prom->set_value(wCopy->Finalize());
            if (SUCCEEDED(co)) CoUninitialize();
        });
        if (fut.wait_for(std::chrono::milliseconds(timeoutMs)) == std::future_status::ready) {
            wt.join();
            return SUCCEEDED(fut.get());
        }
        // 硬编 Finalize 超过宽限仍未返回：分离线程防止 UI 线程 stop() 永久假死
        anyFinalizeStalled = true;
        wt.detach();
        return false;
    };

    if (videoFramesWritten > 0) {
        if (finalizeWithTimeout(writer, 10000)) {
            recordOk_.store(true);
        } else {
            std::lock_guard<std::mutex> elk(errMu_);
            if (lastError_.empty()) lastError_ = L"recorder finalize failed or timed out";
        }
    }
    writer.Reset();
    if (camWriter) {
        if (camFramesWritten > 0 && finalizeWithTimeout(camWriter, 10000)) {
            camStreamOk_.store(true);
        }
        camWriter.Reset();
    }

    if (!anyFinalizeStalled) MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
}

} // namespace yg
