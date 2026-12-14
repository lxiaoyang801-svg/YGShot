#include "dxgi_capture.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <cstring>

namespace yg {

struct DxgiCapturer::OutputDup {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11Texture2D> staging;
    HWND pokeHwnd = nullptr;
    RECT desktopRect{};
    int width = 0;
    int height = 0;
    std::vector<uint8_t> lastFrame;
    bool hasLastFrame = false;

    void reset() {
        if (pokeHwnd) {
            DestroyWindow(pokeHwnd);
            pokeHwnd = nullptr;
        }
        dup.Reset();
        staging.Reset();
        ctx.Reset();
        device.Reset();
        lastFrame.clear();
        lastFrame.shrink_to_fit();
        hasLastFrame = false;
        width = 0;
        height = 0;
        desktopRect = {};
    }
};

namespace {

constexpr wchar_t kPokeClass[] = L"YGShot_DxgiPoke";

// 在指定显示器左上角触发一次 1x1 不可见窗口显隐：零像素绘制，但促使 DWM 立刻提交一帧给 Desktop Duplication
void pokeDwmOnOutput(HWND& pokeHwnd, const RECT& monRect) {
    if (!pokeHwnd) {
        static bool regDone = false;
        HINSTANCE hInst = GetModuleHandleW(nullptr);
        if (!regDone) {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = hInst;
            wc.lpszClassName = kPokeClass;
            RegisterClassExW(&wc);
            regDone = true;
        }
        pokeHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP,
            kPokeClass, L"", WS_POPUP,
            monRect.left, monRect.top, 1, 1,
            nullptr, nullptr, hInst, nullptr);
    }
    if (pokeHwnd) {
        SetWindowPos(pokeHwnd, HWND_TOPMOST, monRect.left, monRect.top, 1, 1,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        ShowWindow(pokeHwnd, SW_HIDE);
    }
}

inline bool rectEquals(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// 32-bit 块操作批量置 Alpha=255（便于 MSVC 自动向量化）
inline void copyRowForceOpaque(uint8_t* dst, const uint8_t* src, int pixelCount) {
    const auto* s32 = reinterpret_cast<const uint32_t*>(src);
    auto* d32 = reinterpret_cast<uint32_t*>(dst);
    for (int x = 0; x < pixelCount; ++x) {
        d32[x] = s32[x] | 0xFF000000u;
    }
}

struct FrameReleaseGuard {
    IDXGIOutputDuplication* dup = nullptr;
    bool active = false;
    ~FrameReleaseGuard() {
        if (active && dup) {
            dup->ReleaseFrame();
        }
    }
};

} // namespace

DxgiCapturer& DxgiCapturer::instance() {
    static DxgiCapturer inst;
    return inst;
}

DxgiCapturer::~DxgiCapturer() {
    release();
}

void DxgiCapturer::clearFrameCache() {
    for (auto& o : outputs_) {
        if (!o) continue;
        o->lastFrame.clear();
        o->lastFrame.shrink_to_fit();
        o->hasLastFrame = false;
    }
}

void DxgiCapturer::release() {
    for (auto& o : outputs_) {
        if (o) o->reset();
    }
    outputs_.clear();
    initialized_ = false;
    failCooldownUntilMs_ = 0;
    cachedBounds_ = {};
}

bool DxgiCapturer::initForBounds(const RECT& bounds) {
    release();
    if (rectW(bounds) <= 0 || rectH(bounds) <= 0) return false;

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
        return false;
    }

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_1,
    };

    int attachedOutputs = 0;
    for (UINT ai = 0; ; ++ai) {
        ComPtr<IDXGIAdapter1> adapter;
        HRESULT hr = factory->EnumAdapters1(ai, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr) || !adapter) continue;

        DXGI_ADAPTER_DESC1 adesc{};
        if (FAILED(adapter->GetDesc1(&adesc))) continue;
        if (adesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

        // 先检查该适配器上是否有附着到桌面的显示器，没有则不建 D3D11 设备
        std::vector<ComPtr<IDXGIOutput>> adapterOutputs;
        for (UINT oi = 0; ; ++oi) {
            ComPtr<IDXGIOutput> output;
            HRESULT ohr = adapter->EnumOutputs(oi, &output);
            if (ohr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(ohr) || !output) continue;
            DXGI_OUTPUT_DESC odesc{};
            if (SUCCEEDED(output->GetDesc(&odesc)) && odesc.AttachedToDesktop) {
                ++attachedOutputs;
                // 旋转屏直接回退 GDI（由 GDI 自动保证方向一致）
                if (odesc.Rotation != DXGI_MODE_ROTATION_IDENTITY) {
                    release();
                    return false;
                }
                adapterOutputs.push_back(output);
            }
        }
        if (adapterOutputs.empty()) continue;

        ComPtr<ID3D11Device> dev;
        ComPtr<ID3D11DeviceContext> ctx;
        D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
        HRESULT dhr = D3D11CreateDevice(
            adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION, &dev, &gotLevel, &ctx);
        if (FAILED(dhr) || !dev || !ctx) {
            release();
            return false;
        }

        for (const auto& output : adapterOutputs) {
            DXGI_OUTPUT_DESC odesc{};
            if (FAILED(output->GetDesc(&odesc))) {
                release();
                return false;
            }
            ComPtr<IDXGIOutput1> out1;
            if (FAILED(output.As(&out1)) || !out1) {
                release();
                return false;
            }
            ComPtr<IDXGIOutputDuplication> dup;
            if (FAILED(out1->DuplicateOutput(dev.Get(), &dup)) || !dup) {
                release();
                return false;
            }
            DXGI_OUTDUPL_DESC ddesc{};
            dup->GetDesc(&ddesc);
            int rw = rectW(odesc.DesktopCoordinates);
            int rh = rectH(odesc.DesktopCoordinates);
            // 仅接受标准 BGRA8 且无旋转、宽高严格匹配的输出；HDR/10bit 或异常拓扑安全回退 GDI
            if (ddesc.ModeDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
                ddesc.Rotation != DXGI_MODE_ROTATION_IDENTITY ||
                rw <= 0 || rh <= 0 ||
                static_cast<int>(ddesc.ModeDesc.Width) != rw ||
                static_cast<int>(ddesc.ModeDesc.Height) != rh) {
                release();
                return false;
            }

            auto item = std::make_unique<OutputDup>();
            item->device = dev;
            item->ctx = ctx;
            item->dup = dup;
            item->desktopRect = odesc.DesktopCoordinates;
            item->width = rw;
            item->height = rh;
            outputs_.push_back(std::move(item));
        }
    }

    if (attachedOutputs <= 0 || static_cast<int>(outputs_.size()) != attachedOutputs) {
        release();
        return false;
    }

    // 校验所有输出合并后的外接边界是否覆盖当前虚拟桌面，防止多显卡遗漏副屏导致黑块
    RECT unionRc = outputs_[0]->desktopRect;
    for (size_t i = 1; i < outputs_.size(); ++i) {
        UnionRect(&unionRc, &unionRc, &outputs_[i]->desktopRect);
    }
    if (!rectEquals(unionRc, bounds)) {
        release();
        return false;
    }

    cachedBounds_ = bounds;
    initialized_ = true;
    return true;
}

bool DxgiCapturer::acquireOutputFrame(OutputDup& out, UINT timeoutMs, bool requireFreshFrame, bool* outFresh) {
    if (outFresh) *outFresh = false;
    if (!out.dup || !out.device || !out.ctx) return false;

    bool poked = false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> res;
        UINT waitMs = (attempt == 0) ? timeoutMs : 25;
        HRESULT hr = out.dup->AcquireNextFrame(waitMs, &info, &res);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            if (!requireFreshFrame && out.hasLastFrame) {
                return true;
            }
            // 静止桌面首次/强制抓帧：轻戳一次 1x1 隐形窗促使 DWM 立刻提交新帧
            if (!poked && attempt == 0) {
                poked = true;
                pokeDwmOnOutput(out.pokeHwnd, out.desktopRect);
                continue;
            }
            return false;
        }
        if (FAILED(hr) || !res) {
            return false;
        }

        FrameReleaseGuard guard{ out.dup.Get(), true };

        // 首次抓帧或强制新帧时，若 DWM 仅返回鼠标元数据帧（LastPresentTime==0），轻戳 DWM 再试一次
        if ((!out.hasLastFrame || requireFreshFrame) && info.LastPresentTime.QuadPart == 0 && attempt == 0) {
            if (!poked) {
                poked = true;
                pokeDwmOnOutput(out.pokeHwnd, out.desktopRect);
            }
            continue;
        }
        if ((!out.hasLastFrame || requireFreshFrame) && info.LastPresentTime.QuadPart == 0) {
            return false;
        }

        // 若本帧仅更新了光标而未重绘画面，且已有缓存桌面帧，直接复用旧桌面像素即可
        if (!requireFreshFrame && out.hasLastFrame && info.LastPresentTime.QuadPart == 0) {
            return true;
        }

        ComPtr<ID3D11Texture2D> desktopTex;
        if (FAILED(res.As(&desktopTex)) || !desktopTex) return false;

        D3D11_TEXTURE2D_DESC td{};
        desktopTex->GetDesc(&td);
        if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
            static_cast<int>(td.Width) != out.width ||
            static_cast<int>(td.Height) != out.height) {
            return false;
        }

        if (!out.staging) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = td.Width;
            sd.Height = td.Height;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(out.device->CreateTexture2D(&sd, nullptr, &out.staging)) || !out.staging) {
                return false;
            }
        }

        out.ctx->CopyResource(out.staging.Get(), desktopTex.Get());

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(out.ctx->Map(out.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return false;
        }

        const size_t dstRowBytes = static_cast<size_t>(out.width) * 4;
        if (mapped.RowPitch < dstRowBytes) {
            out.ctx->Unmap(out.staging.Get(), 0);
            return false;
        }

        const size_t totalBytes = dstRowBytes * static_cast<size_t>(out.height);
        if (out.lastFrame.size() != totalBytes) {
            out.lastFrame.resize(totalBytes);
        }
        const auto* srcBase = static_cast<const uint8_t*>(mapped.pData);
        for (int y = 0; y < out.height; ++y) {
            copyRowForceOpaque(out.lastFrame.data() + static_cast<size_t>(y) * dstRowBytes,
                               srcBase + static_cast<size_t>(y) * mapped.RowPitch,
                               out.width);
        }
        out.ctx->Unmap(out.staging.Get(), 0);
        out.hasLastFrame = true;
        if (outFresh) *outFresh = true;
        return true;
    }

    return out.hasLastFrame;
}

void DxgiCapturer::warmup() {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return;
    RECT cur{ vx, vy, vx + vw, vy + vh };

    if (!initialized_ || !rectEquals(cachedBounds_, cur)) {
        if (!initForBounds(cur)) {
            failCooldownUntilMs_ = GetTickCount64() + 10000;
            return;
        }
    }
    // 轻量尝试预热首帧（超短等待，不阻塞主线程）
    for (auto& out : outputs_) {
        if (out && !out->hasLastFrame) {
            acquireOutputFrame(*out, 8, false);
        }
    }
}

bool DxgiCapturer::captureVirtualScreen(RECT& outVirtualBounds, ImageBuffer& outImage, bool requireFreshFrame) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return false;

    const RECT cur{ vx, vy, vx + vw, vy + vh };
    const ULONGLONG nowMs = GetTickCount64();
    if (!initialized_ || !rectEquals(cachedBounds_, cur)) {
        if (nowMs < failCooldownUntilMs_) {
            return false; // 熔断期内直接 0ms 回退 GDI，绝不反复建设备拖慢截图
        }
        if (!initForBounds(cur)) {
            failCooldownUntilMs_ = nowMs + 10000;
            return false;
        }
    }
    if (outputs_.empty()) return false;

    for (auto& out : outputs_) {
        if (!out) {
            release();
            failCooldownUntilMs_ = nowMs + 10000;
            return false;
        }
        // 先 0ms 立即检查新帧（已预热静止桌面秒回）；无新帧且需新帧时由 1x1 隐形窗唤醒并最多等 25ms
        if (!acquireOutputFrame(*out, 0, requireFreshFrame)) {
            // 任何 Acquire 失败（含 ACCESS_LOST / UAC / 全屏切换）立即重置并进入短暂熔断，交由 GDI 兜底
            if (!requireFreshFrame) {
                release();
                failCooldownUntilMs_ = nowMs + 10000;
            }
            return false;
        }
    }

    // 单显示器快速路径：直接整块拷贝，省去全屏清零与逐行拼装
    if (outputs_.size() == 1 && outputs_[0] && rectEquals(outputs_[0]->desktopRect, cur)) {
        outImage.width = vw;
        outImage.height = vh;
        outImage.pixels = outputs_[0]->lastFrame;
        outVirtualBounds = cur;
        return true;
    }

    // 多显示器：先初始化不透明黑底，再按各自物理坐标安全贴入
    const size_t totalBytes = static_cast<size_t>(vw) * static_cast<size_t>(vh) * 4;
    outImage.width = vw;
    outImage.height = vh;
    outImage.pixels.resize(totalBytes);
    {
        auto* p32 = reinterpret_cast<uint32_t*>(outImage.pixels.data());
        const size_t count = static_cast<size_t>(vw) * static_cast<size_t>(vh);
        for (size_t i = 0; i < count; ++i) p32[i] = 0xFF000000u;
    }

    for (const auto& out : outputs_) {
        if (!out || !out->hasLastFrame) continue;
        const int ox = out->desktopRect.left - vx;
        const int oy = out->desktopRect.top - vy;
        const int srcX0 = std::max(0, -ox);
        const int srcY0 = std::max(0, -oy);
        const int dstX0 = std::max(0, ox);
        const int dstY0 = std::max(0, oy);
        const int copyW = std::min(out->width - srcX0, vw - dstX0);
        const int copyH = std::min(out->height - srcY0, vh - dstY0);
        if (copyW <= 0 || copyH <= 0) continue;

        const size_t rowCopyBytes = static_cast<size_t>(copyW) * 4;
        const size_t srcStride = static_cast<size_t>(out->width) * 4;
        const size_t dstStride = static_cast<size_t>(vw) * 4;
        for (int y = 0; y < copyH; ++y) {
            const uint8_t* srcRow = out->lastFrame.data() + static_cast<size_t>(srcY0 + y) * srcStride + static_cast<size_t>(srcX0) * 4;
            uint8_t* dstRow = outImage.pixels.data() + static_cast<size_t>(dstY0 + y) * dstStride + static_cast<size_t>(dstX0) * 4;
            std::memcpy(dstRow, srcRow, rowCopyBytes);
        }
    }

    outVirtualBounds = cur;
    return true;
}

bool DxgiCapturer::captureRectToBgra(const RECT& screenRect, uint32_t* dstBgra, bool* outFrameUpdated) {
    if (outFrameUpdated) *outFrameUpdated = false;
    const int rw = rectW(screenRect);
    const int rh = rectH(screenRect);
    if (!dstBgra || rw <= 0 || rh <= 0) return false;

    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return false;

    const RECT cur{ vx, vy, vx + vw, vy + vh };
    const ULONGLONG nowMs = GetTickCount64();
    if (!initialized_ || !rectEquals(cachedBounds_, cur)) {
        if (nowMs < failCooldownUntilMs_) return false;
        if (!initForBounds(cur)) {
            failCooldownUntilMs_ = nowMs + 10000;
            return false;
        }
    }
    if (outputs_.empty()) return false;

    bool anyIntersect = false;
    bool anyFresh = false;
    for (auto& out : outputs_) {
        if (!out) continue;
        RECT inter{};
        if (!IntersectRect(&inter, &out->desktopRect, &screenRect)) continue;
        anyIntersect = true;
        bool fresh = false;
        if (!acquireOutputFrame(*out, 0, false, &fresh)) {
            release();
            failCooldownUntilMs_ = nowMs + 10000;
            return false;
        }
        if (fresh) anyFresh = true;
    }
    if (!anyIntersect) return false;
    if (outFrameUpdated) *outFrameUpdated = anyFresh;

    // 若本次仅探测是否有新帧且所有相交屏幕均未重绘，无需重复拷贝像素
    if (outFrameUpdated && !anyFresh) {
        return true;
    }

    auto* dstBytes = reinterpret_cast<uint8_t*>(dstBgra);
    const size_t dstStride = static_cast<size_t>(rw) * 4;
    for (const auto& out : outputs_) {
        if (!out || !out->hasLastFrame) continue;
        RECT inter{};
        if (!IntersectRect(&inter, &out->desktopRect, &screenRect)) continue;

        const int srcX0 = inter.left - out->desktopRect.left;
        const int srcY0 = inter.top - out->desktopRect.top;
        const int dstX0 = inter.left - screenRect.left;
        const int dstY0 = inter.top - screenRect.top;
        const int copyW = rectW(inter);
        const int copyH = rectH(inter);
        if (copyW <= 0 || copyH <= 0) continue;

        const size_t rowCopyBytes = static_cast<size_t>(copyW) * 4;
        const size_t srcStride = static_cast<size_t>(out->width) * 4;
        for (int y = 0; y < copyH; ++y) {
            const uint8_t* srcRow = out->lastFrame.data() + static_cast<size_t>(srcY0 + y) * srcStride + static_cast<size_t>(srcX0) * 4;
            uint8_t* dstRow = dstBytes + static_cast<size_t>(dstY0 + y) * dstStride + static_cast<size_t>(dstX0) * 4;
            std::memcpy(dstRow, srcRow, rowCopyBytes);
        }
    }
    return true;
}

} // namespace yg
