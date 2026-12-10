#include "wgc_capture.h"

#include <d3d11.h>
#include <dxgi.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <cstring>

namespace yg {

namespace {

using FnRoGetActivationFactory = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
using FnWindowsCreateStringReference = HRESULT(WINAPI*)(PCWSTR, UINT32, HSTRING_HEADER*, HSTRING*);
using FnCreateDirect3D11DeviceFromDXGIDevice = HRESULT(WINAPI*)(IDXGIDevice*, IInspectable**);

struct DynamicWinRtApis {
    HMODULE combase = nullptr;
    HMODULE d3d11 = nullptr;
    FnRoGetActivationFactory roGetFactory = nullptr;
    FnWindowsCreateStringReference createStrRef = nullptr;
    FnCreateDirect3D11DeviceFromDXGIDevice createD3D11Interop = nullptr;
    bool loaded = false;

    bool ensureLoaded() {
        if (loaded) return roGetFactory && createStrRef && createD3D11Interop;
        loaded = true;
        combase = LoadLibraryW(L"combase.dll");
        d3d11 = LoadLibraryW(L"d3d11.dll");
        if (combase) {
            roGetFactory = reinterpret_cast<FnRoGetActivationFactory>(GetProcAddress(combase, "RoGetActivationFactory"));
            createStrRef = reinterpret_cast<FnWindowsCreateStringReference>(GetProcAddress(combase, "WindowsCreateStringReference"));
        }
        if (d3d11) {
            createD3D11Interop = reinterpret_cast<FnCreateDirect3D11DeviceFromDXGIDevice>(
                GetProcAddress(d3d11, "CreateDirect3D11DeviceFromDXGIDevice"));
        }
        return roGetFactory && createStrRef && createD3D11Interop;
    }

    template <typename T>
    HRESULT getActivationFactory(const wchar_t* className, ComPtr<T>& out) {
        if (!ensureLoaded()) return E_NOTIMPL;
        HSTRING_HEADER hdr{};
        HSTRING hs = nullptr;
        HRESULT hr = createStrRef(className, static_cast<UINT32>(wcslen(className)), &hdr, &hs);
        if (FAILED(hr)) return hr;
        return roGetFactory(hs, __uuidof(T), reinterpret_cast<void**>(out.ReleaseAndGetAddressOf()));
    }
};

DynamicWinRtApis& winrtApis() {
    static DynamicWinRtApis apis;
    return apis;
}

} // namespace

bool isWgcWindowCaptureSupported(std::wstring* outReason) {
    if (!winrtApis().ensureLoaded()) {
        if (outReason) *outReason = L"当前 Windows 缺少 WinRT / Direct3D11 捕获接口（需要 Windows 10 1903 及以上版本）";
        return false;
    }

    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSessionStatics> statics;
    HRESULT hr = winrtApis().getActivationFactory(
        RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession, statics);
    if (FAILED(hr) || !statics) {
        if (outReason) *outReason = L"当前系统不支持 Windows Graphics Capture (WGC)，需要 Windows 10 1903 及以上版本";
        return false;
    }

    boolean supported = FALSE;
    hr = statics->IsSupported(&supported);
    if (FAILED(hr) || !supported) {
        if (outReason) *outReason = L"系统报告当前环境不支持 WGC 窗口捕获";
        return false;
    }

    // 同时验证 FreeThreaded 帧池接口存在（Win10 1903+ 引入）
    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2> poolStatics;
    hr = winrtApis().getActivationFactory(
        RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool, poolStatics);
    if (FAILED(hr) || !poolStatics) {
        if (outReason) *outReason = L"当前系统版本不支持后台自由线程 WGC 帧池（需 Windows 10 1903+）";
        return false;
    }
    return true;
}

struct WgcWindowCapturer::Impl {
    ComPtr<ID3D11Device> d3dDev;
    ComPtr<ID3D11DeviceContext> d3dCtx;
    ComPtr<ID3D11Texture2D> stagingTex;
    int stagingW = 0;
    int stagingH = 0;

    ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice> winrtDev;
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem> item;
    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool> framePool;
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession> session;
    ABI::Windows::Graphics::SizeInt32 poolSize{ 0, 0 };

    std::vector<uint8_t> lastFrame;
    int lastW = 0;
    int lastH = 0;
    bool monitorMode = false;
    RECT cropInMon{};
};

WgcWindowCapturer::WgcWindowCapturer() = default;
WgcWindowCapturer::~WgcWindowCapturer() { close(); }

bool WgcWindowCapturer::init(HWND targetHwnd, std::wstring* outError) {
    close();
    if (!targetHwnd || !IsWindow(targetHwnd) || !IsWindowVisible(targetHwnd)) {
        if (outError) *outError = L"目标窗口无效或已关闭";
        return false;
    }
    if (!isWgcWindowCaptureSupported(outError)) {
        return false;
    }

    auto impl = std::make_unique<Impl>();

    // 1) 创建独立 D3D11 设备并包装为 WinRT IDirect3DDevice
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
        impl->d3dDev.ReleaseAndGetAddressOf(), nullptr, impl->d3dCtx.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !impl->d3dDev) {
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
            impl->d3dDev.ReleaseAndGetAddressOf(), nullptr, impl->d3dCtx.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !impl->d3dDev) {
            if (outError) *outError = L"WGC 创建 D3D11 捕获设备失败";
            return false;
        }
    }

    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(impl->d3dDev.As(&dxgiDev)) || !dxgiDev) {
        if (outError) *outError = L"WGC 获取 DXGI 设备失败";
        return false;
    }

    ComPtr<IInspectable> devInsp;
    hr = winrtApis().createD3D11Interop(dxgiDev.Get(), devInsp.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !devInsp || FAILED(devInsp.As(&impl->winrtDev)) || !impl->winrtDev) {
        if (outError) *outError = L"WGC 桥接 WinRT Direct3D 设备失败";
        return false;
    }

    // 2) 通过 IGraphicsCaptureItemInterop::CreateForWindow 绑定目标窗口
    ComPtr<IGraphicsCaptureItemInterop> interop;
    hr = winrtApis().getActivationFactory(
        RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem, interop);
    if (FAILED(hr) || !interop) {
        if (outError) *outError = L"WGC 获取窗口捕获工厂失败";
        return false;
    }

    hr = interop->CreateForWindow(
        targetHwnd,
        __uuidof(ABI::Windows::Graphics::Capture::IGraphicsCaptureItem),
        reinterpret_cast<void**>(impl->item.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !impl->item) {
        if (outError) *outError = L"无法绑定目标窗口进行 WGC 纯净捕获（窗口可能受权限保护或已最小化）";
        return false;
    }

    ABI::Windows::Graphics::SizeInt32 sz{};
    hr = impl->item->get_Size(&sz);
    if (FAILED(hr) || sz.Width < 16 || sz.Height < 16) {
        if (outError) *outError = L"目标窗口当前尺寸无效（可能已最小化）";
        return false;
    }
    impl->poolSize = sz;

    // 3) 创建 FreeThreaded 帧池（可在录屏后台线程直接轮询 TryGetNextFrame，不依赖 UI DispatcherQueue）
    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2> poolStatics;
    hr = winrtApis().getActivationFactory(
        RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool, poolStatics);
    if (FAILED(hr) || !poolStatics) {
        if (outError) *outError = L"WGC 创建后台帧池工厂失败";
        return false;
    }

    hr = poolStatics->CreateFreeThreaded(
        impl->winrtDev.Get(),
        ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
        2,
        sz,
        impl->framePool.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !impl->framePool) {
        if (outError) *outError = L"WGC 创建单窗口帧池失败";
        return false;
    }

    hr = impl->framePool->CreateCaptureSession(impl->item.Get(), impl->session.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !impl->session) {
        if (outError) *outError = L"WGC 创建捕获会话失败";
        return false;
    }

    // 开启光标捕获，并在 Win11 上隐藏系统自带黄色捕获提示框（不支持则静默忽略）
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession2> s2;
    if (SUCCEEDED(impl->session.As(&s2)) && s2) {
        s2->put_IsCursorCaptureEnabled(TRUE);
    }
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession3> s3;
    if (SUCCEEDED(impl->session.As(&s3)) && s3) {
        s3->put_IsBorderRequired(FALSE);
    }

    hr = impl->session->StartCapture();
    if (FAILED(hr)) {
        if (outError) *outError = L"WGC 启动单窗口捕获会话失败";
        return false;
    }

    targetHwnd_ = targetHwnd;
    impl_ = std::move(impl);
    return true;
}

bool WgcWindowCapturer::initForMonitor(HMONITOR hMon, RECT cropInMon, std::wstring* outError) {
    close();
    if (!hMon || rectW(cropInMon) < 16 || rectH(cropInMon) < 16) {
        if (outError) *outError = L"显示器或选区参数无效";
        return false;
    }
    if (!isWgcWindowCaptureSupported(outError)) {
        return false;
    }

    auto impl = std::make_unique<Impl>();
    impl->monitorMode = true;
    impl->cropInMon = cropInMon;

    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
        impl->d3dDev.ReleaseAndGetAddressOf(), nullptr, impl->d3dCtx.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !impl->d3dDev) {
        if (outError) *outError = L"WGC 创建 D3D11 设备失败";
        return false;
    }

    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(impl->d3dDev.As(&dxgiDev)) || !dxgiDev) return false;

    ComPtr<IInspectable> devInsp;
    hr = winrtApis().createD3D11Interop(dxgiDev.Get(), devInsp.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !devInsp || FAILED(devInsp.As(&impl->winrtDev)) || !impl->winrtDev) return false;

    ComPtr<IGraphicsCaptureItemInterop> interop;
    hr = winrtApis().getActivationFactory(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem, interop);
    if (FAILED(hr) || !interop) return false;

    hr = interop->CreateForMonitor(
        hMon,
        __uuidof(ABI::Windows::Graphics::Capture::IGraphicsCaptureItem),
        reinterpret_cast<void**>(impl->item.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !impl->item) return false;

    ABI::Windows::Graphics::SizeInt32 sz{};
    hr = impl->item->get_Size(&sz);
    if (FAILED(hr) || sz.Width < 16 || sz.Height < 16) return false;
    impl->poolSize = sz;

    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2> poolStatics;
    hr = winrtApis().getActivationFactory(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool, poolStatics);
    if (FAILED(hr) || !poolStatics) return false;

    hr = poolStatics->CreateFreeThreaded(
        impl->winrtDev.Get(),
        ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
        2,
        sz,
        impl->framePool.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !impl->framePool) return false;

    hr = impl->framePool->CreateCaptureSession(impl->item.Get(), impl->session.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !impl->session) return false;

    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession2> s2;
    if (SUCCEEDED(impl->session.As(&s2)) && s2) s2->put_IsCursorCaptureEnabled(TRUE);
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession3> s3;
    if (SUCCEEDED(impl->session.As(&s3)) && s3) s3->put_IsBorderRequired(FALSE);

    if (FAILED(impl->session->StartCapture())) return false;

    targetHwnd_ = nullptr;
    impl_ = std::move(impl);
    return true;
}

bool WgcWindowCapturer::grabLatestFrameBgra(std::vector<uint8_t>& outBgra, int& outW, int& outH, bool* outChanged) {
    if (outChanged) *outChanged = false;
    if (!impl_ || !impl_->framePool) return false;
    if (!impl_->monitorMode && (!targetHwnd_ || !IsWindow(targetHwnd_))) return false;

    // 排空队列只保留最新一帧，减少延迟
    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame> latest;
    for (;;) {
        ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame> next;
        HRESULT hr = impl_->framePool->TryGetNextFrame(next.GetAddressOf());
        if (FAILED(hr) || !next) break;
        latest = std::move(next);
    }

    bool needRecreate = false;
    ABI::Windows::Graphics::SizeInt32 newPoolSize{};

    if (latest) {
        ABI::Windows::Graphics::SizeInt32 contentSz{};
        latest->get_ContentSize(&contentSz);

        ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface> surf;
        if (SUCCEEDED(latest->get_Surface(surf.GetAddressOf())) && surf) {
            ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            if (SUCCEEDED(surf.As(&access)) && access) {
                ComPtr<ID3D11Texture2D> tex;
                if (SUCCEEDED(access->GetInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex.GetAddressOf()))) && tex) {
                    D3D11_TEXTURE2D_DESC td{};
                    tex->GetDesc(&td);
                    const int texW = static_cast<int>(td.Width);
                    const int texH = static_cast<int>(td.Height);

                    int srcX = 0, srcY = 0;
                    int copyW = std::clamp<int>(contentSz.Width > 0 ? contentSz.Width : texW, 1, texW);
                    int copyH = std::clamp<int>(contentSz.Height > 0 ? contentSz.Height : texH, 1, texH);
                    if (impl_->monitorMode) {
                        srcX = std::clamp<int>(impl_->cropInMon.left, 0, std::max(0, texW - 1));
                        srcY = std::clamp<int>(impl_->cropInMon.top, 0, std::max(0, texH - 1));
                        copyW = std::clamp<int>(rectW(impl_->cropInMon), 1, texW - srcX);
                        copyH = std::clamp<int>(rectH(impl_->cropInMon), 1, texH - srcY);
                    }

                    // Staging 纹理仅按实际需要拷贝的选区大小创建，用 CopySubresourceRegion 省去整屏带宽浪费！
                    if (!impl_->stagingTex || impl_->stagingW != copyW || impl_->stagingH != copyH) {
                        impl_->stagingTex.Reset();
                        D3D11_TEXTURE2D_DESC sd{};
                        sd.Width = static_cast<UINT>(copyW);
                        sd.Height = static_cast<UINT>(copyH);
                        sd.MipLevels = 1;
                        sd.ArraySize = 1;
                        sd.Format = td.Format;
                        sd.SampleDesc.Count = 1;
                        sd.Usage = D3D11_USAGE_STAGING;
                        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        if (SUCCEEDED(impl_->d3dDev->CreateTexture2D(&sd, nullptr, impl_->stagingTex.ReleaseAndGetAddressOf()))) {
                            impl_->stagingW = copyW;
                            impl_->stagingH = copyH;
                        }
                    }

                    if (impl_->stagingTex) {
                        D3D11_BOX box{ static_cast<UINT>(srcX), static_cast<UINT>(srcY), 0,
                                       static_cast<UINT>(srcX + copyW), static_cast<UINT>(srcY + copyH), 1 };
                        impl_->d3dCtx->CopySubresourceRegion(impl_->stagingTex.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(impl_->d3dCtx->Map(impl_->stagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                            const size_t rowBytes = static_cast<size_t>(copyW) * 4;
                            impl_->lastFrame.resize(rowBytes * static_cast<size_t>(copyH));
                            const uint8_t* srcBase = static_cast<const uint8_t*>(mapped.pData);
                            for (int y = 0; y < copyH; ++y) {
                                std::memcpy(impl_->lastFrame.data() + static_cast<size_t>(y) * rowBytes,
                                            srcBase + static_cast<size_t>(y) * mapped.RowPitch, rowBytes);
                            }
                            impl_->d3dCtx->Unmap(impl_->stagingTex.Get(), 0);
                            impl_->lastW = copyW;
                            impl_->lastH = copyH;
                            if (outChanged) *outChanged = true;
                        }
                    }
                }
            }
        }

        if (contentSz.Width >= 16 && contentSz.Height >= 16 &&
            (contentSz.Width != impl_->poolSize.Width || contentSz.Height != impl_->poolSize.Height)) {
            needRecreate = true;
            newPoolSize = contentSz;
        }

        // 先显式关闭并释放当前帧对象（连同其 Surface），再执行 FramePool::Recreate，杜绝旧池释放期间悬空引用
        ComPtr<ABI::Windows::Foundation::IClosable> frameCloser;
        if (SUCCEEDED(latest.As(&frameCloser)) && frameCloser) frameCloser->Close();
        latest.Reset();
    }

    // 窗口/屏幕尺寸变化时重建帧池（此时已无任何活跃旧帧）
    if (needRecreate) {
        impl_->poolSize = newPoolSize;
        impl_->framePool->Recreate(
            impl_->winrtDev.Get(),
            ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
            2,
            newPoolSize);
    }

    if (impl_->lastFrame.empty() || impl_->lastW <= 0 || impl_->lastH <= 0) {
        return false;
    }
    // 只有真的拿到新帧（或输出缓冲尺寸不匹配）才整帧拷贝；未变化时调用方缓冲里已是同一内容，
    // 原先无条件 outBgra = lastFrame 等于每帧白拷 8MB（1080p）。
    if ((outChanged && *outChanged) || outBgra.size() != impl_->lastFrame.size()) {
        outBgra = impl_->lastFrame;
    }
    outW = impl_->lastW;
    outH = impl_->lastH;
    return true;
}

bool WgcWindowCapturer::getTargetWindowRect(RECT& outScreenRect) const {
    if (!targetHwnd_ || !IsWindow(targetHwnd_) || IsIconic(targetHwnd_)) return false;
    if (SUCCEEDED(DwmGetWindowAttribute(targetHwnd_, DWMWA_EXTENDED_FRAME_BOUNDS, &outScreenRect, sizeof(outScreenRect)))) {
        if (rectW(outScreenRect) > 16 && rectH(outScreenRect) > 16) return true;
    }
    return GetWindowRect(targetHwnd_, &outScreenRect) != FALSE && rectW(outScreenRect) > 16 && rectH(outScreenRect) > 16;
}

void WgcWindowCapturer::close() {
    if (impl_) {
        if (impl_->session) {
            ComPtr<ABI::Windows::Foundation::IClosable> cl;
            if (SUCCEEDED(impl_->session.As(&cl)) && cl) cl->Close();
            impl_->session.Reset();
        }
        if (impl_->framePool) {
            ComPtr<ABI::Windows::Foundation::IClosable> cl;
            if (SUCCEEDED(impl_->framePool.As(&cl)) && cl) cl->Close();
            impl_->framePool.Reset();
        }
        impl_->item.Reset();
        impl_->winrtDev.Reset();
        impl_->stagingTex.Reset();
        impl_->d3dCtx.Reset();
        impl_->d3dDev.Reset();
        impl_.reset();
    }
    targetHwnd_ = nullptr;
}

} // namespace yg
