#include "wgc_monitor_capture.h"

#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <dxgi1_6.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <string>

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
            roGetFactory = reinterpret_cast<FnRoGetActivationFactory>(
                GetProcAddress(combase, "RoGetActivationFactory"));
            createStrRef = reinterpret_cast<FnWindowsCreateStringReference>(
                GetProcAddress(combase, "WindowsCreateStringReference"));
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

constexpr float kPqAbsoluteNits = 10000.0f;
constexpr float kSdrReferenceWhiteNits = 80.0f;
constexpr float kSdrOutputWhiteNits = 100.0f;
constexpr float kSdrOutputBlackNits = 0.1f;
constexpr float kHdrInputBlackNits = 0.001f;
constexpr float kEpsilon = 1.0e-6f;
constexpr float kHdrSdrTransitionStart = 1.001f;
constexpr float kHdrSdrTransitionEnd = kSdrOutputWhiteNits / kSdrReferenceWhiteNits;
constexpr int kHdrLutSize = 2048;
constexpr size_t kFrameQueueCapacity = 4;

float nitsToPq(float nits) {
    const float p = std::pow(std::max(nits, 0.0f) / kPqAbsoluteNits, 0.159301758f);
    return std::pow((0.8359375f + 78.84375f * p) / (1.0f + 18.6875f * p), 78.84375f);
}

float pqToNits(float value) {
    const float p = std::pow(std::max(value, 0.0f), 1.0f / 78.84375f);
    const float numerator = std::max(p - 0.8359375f, 0.0f);
    const float denominator = std::max(78.84375f - 18.6875f * p, kEpsilon);
    return std::pow(numerator / denominator, 1.0f / 0.159301758f) * kPqAbsoluteNits;
}

float bt2390MapLinearLuma(float linearLuma, float peakNits) {
    const float inputWhite = std::max(peakNits, kSdrOutputWhiteNits + 0.001f);
    const float inputBlack = kHdrInputBlackNits;
    const float outputWhite = kSdrOutputWhiteNits;
    const float outputBlack = kSdrOutputBlackNits;
    const float denominator = std::max(inputWhite - inputBlack, kEpsilon);
    const float minLuminance = (outputBlack - inputBlack) / denominator;
    const float maxLuminance = (outputWhite - inputBlack) / denominator;
    const float kneeStart = 1.5f * maxLuminance - 0.5f;
    const float black = minLuminance;
    float y = (nitsToPq(std::max(linearLuma * kSdrReferenceWhiteNits, kHdrInputBlackNits)) -
               nitsToPq(inputBlack)) /
              (nitsToPq(inputWhite) - nitsToPq(inputBlack));

    if (y >= kneeStart) {
        const float t = (y - kneeStart) / std::max(1.0f - kneeStart, kEpsilon);
        const float t2 = t * t;
        const float t3 = t2 * t;
        y = (2.0f * t3 - 3.0f * t2 + 1.0f) * kneeStart +
            (t3 - 2.0f * t2 + t) * (1.0f - kneeStart) +
            (-2.0f * t3 + 3.0f * t2) * maxLuminance;
    }
    if (y >= 0.0f) y += black * std::pow(std::max(1.0f - y, 0.0f), 4.0f);
    y = std::clamp(y * denominator + inputBlack, outputBlack, outputWhite);
    return std::max(pqToNits(y) / kSdrReferenceWhiteNits, 0.0f);
}

struct HdrConverter {
    float sdrWhiteNits = 80.0f;
    float peakNits = 1000.0f;
    float inputMax = 1.0f;
    float invStep = 0.0f;
    std::vector<float> lut;

    void init(float sdrWhite, float peak) {
        sdrWhiteNits = std::isfinite(sdrWhite) ? std::max(sdrWhite, 1.0f) : 80.0f;
        peakNits = std::isfinite(peak) ? std::max(peak, 1.0f) : 1000.0f;
        inputMax = std::max(peakNits / kSdrReferenceWhiteNits, 1.0f);
        const float step = inputMax / static_cast<float>(kHdrLutSize - 1);
        invStep = step > kEpsilon ? 1.0f / step : 0.0f;
        lut.resize(kHdrLutSize);
        for (int i = 0; i < kHdrLutSize; ++i) {
            lut[static_cast<size_t>(i)] =
                bt2390MapLinearLuma(static_cast<float>(i) * step, peakNits);
        }
    }

    float mapLuma(float luma) const {
        const float pos = std::clamp(luma, 0.0f, inputMax) * invStep;
        const int index = std::min(static_cast<int>(pos), kHdrLutSize - 1);
        const int next = std::min(index + 1, kHdrLutSize - 1);
        const float t = pos - static_cast<float>(index);
        return lut[static_cast<size_t>(index)] * (1.0f - t) +
               lut[static_cast<size_t>(next)] * t;
    }
};

float halfToFloat(uint16_t value) {
    const uint16_t sign = static_cast<uint16_t>((value >> 15) & 0x1u);
    const uint16_t exponent = static_cast<uint16_t>((value >> 10) & 0x1fu);
    const uint16_t mantissa = static_cast<uint16_t>(value & 0x3ffu);
    float result = 0.0f;
    if (exponent == 0) {
        if (mantissa != 0) {
            result = std::ldexp(static_cast<float>(mantissa), -24);
        }
    } else if (exponent == 31) {
        result = mantissa ? std::numeric_limits<float>::quiet_NaN()
                          : std::numeric_limits<float>::infinity();
    } else {
        result = std::ldexp(1.0f + static_cast<float>(mantissa) / 1024.0f,
                            static_cast<int>(exponent) - 15);
    }
    return sign ? -result : result;
}

float linearToSrgb(float value) {
    value = std::clamp(value, 0.0f, 1.0f);
    return value <= 0.0031308f ? value * 12.92f
                              : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
}

uint32_t convertHdrPixel(const uint8_t* src, const HdrConverter& converter) {
    uint16_t values[4]{};
    std::memcpy(values, src, sizeof(values));
    float rgb[3] = { halfToFloat(values[0]), halfToFloat(values[1]), halfToFloat(values[2]) };
    if (!std::isfinite(rgb[0])) rgb[0] = 0.0f;
    if (!std::isfinite(rgb[1])) rgb[1] = 0.0f;
    if (!std::isfinite(rgb[2])) rgb[2] = 0.0f;
    const float inverseBoost = kSdrReferenceWhiteNits / converter.sdrWhiteNits;
    for (float& channel : rgb) channel = std::max(channel * inverseBoost, 0.0f);

    const float original[3] = { rgb[0], rgb[1], rgb[2] };
    const float inputMax = std::max(rgb[0], std::max(rgb[1], rgb[2]));
    if (inputMax > kHdrSdrTransitionStart) {
        const float lumaIn = std::max(
            0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2], 0.0f);
        if (lumaIn <= kEpsilon) {
            rgb[0] = rgb[1] = rgb[2] = 0.0f;
        } else {
            const float lumaOut = converter.mapLuma(lumaIn);
            const float scale = lumaOut / lumaIn;
            for (float& channel : rgb) channel *= scale;
            const float maxChannel = std::max(rgb[0], std::max(rgb[1], rgb[2]));
            if (maxChannel > 1.0f) {
                for (float& channel : rgb) channel /= maxChannel;
            }
            if (inputMax < kHdrSdrTransitionEnd) {
                const float t = std::clamp(
                    (inputMax - kHdrSdrTransitionStart) /
                        (kHdrSdrTransitionEnd - kHdrSdrTransitionStart),
                    0.0f, 1.0f);
                const float weight = t * t * (3.0f - 2.0f * t);
                for (int i = 0; i < 3; ++i) {
                    rgb[i] = original[i] + (rgb[i] - original[i]) * weight;
                }
            }
        }
    }

    const uint32_t b = static_cast<uint32_t>(std::lround(linearToSrgb(rgb[2]) * 255.0f));
    const uint32_t g = static_cast<uint32_t>(std::lround(linearToSrgb(rgb[1]) * 255.0f));
    const uint32_t r = static_cast<uint32_t>(std::lround(linearToSrgb(rgb[0]) * 255.0f));
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

bool isHdrColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace) {
    return colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
           colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P2020;
}

} // namespace

struct WgcMonitorCapturer::Impl {
    struct Frame {
        std::vector<uint8_t> bgra;
        int width = 0;
        int height = 0;
        uint64_t sequence = 0;
    };

    HMONITOR monitor = nullptr;
    RECT cropInMonitor{};
    bool includeCursor = false;

    std::thread worker;
    std::atomic<bool> stop{ false };
    std::atomic<bool> running{ false };
    std::atomic<bool> ready{ false };
    std::atomic<bool> pauseRequested{ false };
    std::atomic<bool> paused{ false };
    std::atomic<bool> pauseAck{ false };

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::shared_ptr<Frame>> queue;
    uint64_t nextSequence = 0;
    uint64_t consumedSequence = 0;
    std::wstring error;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> staging;
    int stagingWidth = 0;
    int stagingHeight = 0;
    DXGI_FORMAT stagingFormat = DXGI_FORMAT_UNKNOWN;

    ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice> winrtDevice;
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem> item;
    ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool> framePool;
    ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession> session;
    ABI::Windows::Graphics::SizeInt32 poolSize{};
    bool hdrActive = false;
    HdrConverter hdrConverter;

    void setError(const wchar_t* message) {
        std::lock_guard<std::mutex> lock(mutex);
        error = message ? message : L"WGC 显示器采集失败";
    }

    void resetSession() {
        if (framePool) {
            ComPtr<ABI::Windows::Foundation::IClosable> closer;
            if (SUCCEEDED(framePool.As(&closer)) && closer) closer->Close();
        }
        if (session) {
            ComPtr<ABI::Windows::Foundation::IClosable> closer;
            if (SUCCEEDED(session.As(&closer)) && closer) closer->Close();
        }
        framePool.Reset();
        session.Reset();
        item.Reset();
        staging.Reset();
        stagingWidth = stagingHeight = 0;
        stagingFormat = DXGI_FORMAT_UNKNOWN;
        poolSize = {};
    }

    void resetDevice() {
        resetSession();
        winrtDevice.Reset();
        context.Reset();
        device.Reset();
    }

    bool detectHdr(float& sdrWhite, float& peakNits) {
        sdrWhite = 80.0f;
        peakNits = 1000.0f;
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) return false;

        for (UINT adapterIndex = 0;; ++adapterIndex) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(adapterIndex, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            if (!adapter) continue;
            for (UINT outputIndex = 0;; ++outputIndex) {
                ComPtr<IDXGIOutput> output;
                if (adapter->EnumOutputs(outputIndex, &output) == DXGI_ERROR_NOT_FOUND) break;
                if (!output) continue;
                DXGI_OUTPUT_DESC desc{};
                if (FAILED(output->GetDesc(&desc)) || desc.Monitor != monitor) continue;
                ComPtr<IDXGIOutput6> output6;
                if (SUCCEEDED(output.As(&output6)) && output6) {
                    DXGI_OUTPUT_DESC1 desc1{};
                    if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                        if (std::isfinite(desc1.MaxLuminance) && desc1.MaxLuminance > 0.0f) {
                            peakNits = desc1.MaxLuminance;
                        }
                        return isHdrColorSpace(desc1.ColorSpace);
                    }
                }
                return false;
            }
        }
        return false;
    }

    bool ensureDevice() {
        if (device && context) {
            HRESULT reason = device->GetDeviceRemovedReason();
            if (reason == S_OK) return true;
        }
        resetDevice();
        const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        HRESULT hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
            device.ReleaseAndGetAddressOf(), nullptr, context.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !device || !context) {
            hr = D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                device.ReleaseAndGetAddressOf(), nullptr, context.ReleaseAndGetAddressOf());
        }
        if (FAILED(hr) || !device || !context) return false;

        ComPtr<IDXGIDevice> dxgiDevice;
        if (FAILED(device.As(&dxgiDevice)) || !dxgiDevice) return false;
        ComPtr<IInspectable> inspectable;
        hr = winrtApis().createD3D11Interop(dxgiDevice.Get(), inspectable.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !inspectable) return false;
        if (FAILED(inspectable.As(&winrtDevice)) || !winrtDevice) return false;

        float sdrWhite = 80.0f;
        float peakNits = 1000.0f;
        hdrActive = detectHdr(sdrWhite, peakNits);
        if (hdrActive) hdrConverter.init(sdrWhite, peakNits);
        return true;
    }

    bool createSession() {
        if (!ensureDevice()) return false;
        ComPtr<IGraphicsCaptureItemInterop> interop;
        if (FAILED(winrtApis().getActivationFactory(
                RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem, interop)) || !interop) {
            return false;
        }
        if (FAILED(interop->CreateForMonitor(
                monitor,
                __uuidof(ABI::Windows::Graphics::Capture::IGraphicsCaptureItem),
                reinterpret_cast<void**>(item.ReleaseAndGetAddressOf()))) ||
            !item) {
            return false;
        }

        ABI::Windows::Graphics::SizeInt32 size{};
        if (FAILED(item->get_Size(&size)) || size.Width < 16 || size.Height < 16) return false;
        poolSize = size;

        ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2> poolStatics;
        if (FAILED(winrtApis().getActivationFactory(
                RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool, poolStatics)) ||
            !poolStatics) {
            return false;
        }
        const ABI::Windows::Graphics::DirectX::DirectXPixelFormat pixelFormat =
            hdrActive ? ABI::Windows::Graphics::DirectX::DirectXPixelFormat_R16G16B16A16Float
                      : ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized;
        if (FAILED(poolStatics->CreateFreeThreaded(
                winrtDevice.Get(), pixelFormat, 3, size,
                framePool.ReleaseAndGetAddressOf())) ||
            !framePool) {
            return false;
        }
        if (FAILED(framePool->CreateCaptureSession(item.Get(), session.ReleaseAndGetAddressOf())) ||
            !session) {
            return false;
        }

        ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession2> session2;
        if (SUCCEEDED(session.As(&session2)) && session2) {
            session2->put_IsCursorCaptureEnabled(includeCursor ? TRUE : FALSE);
        }
        ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSession3> session3;
        if (SUCCEEDED(session.As(&session3)) && session3) {
            session3->put_IsBorderRequired(FALSE);
        }
        return SUCCEEDED(session->StartCapture());
    }

    bool ensureStaging(const D3D11_TEXTURE2D_DESC& desc, int width, int height) {
        if (staging && stagingWidth == width && stagingHeight == height &&
            stagingFormat == desc.Format) {
            return true;
        }
        staging.Reset();
        D3D11_TEXTURE2D_DESC stagingDesc{};
        stagingDesc.Width = static_cast<UINT>(width);
        stagingDesc.Height = static_cast<UINT>(height);
        stagingDesc.MipLevels = 1;
        stagingDesc.ArraySize = 1;
        stagingDesc.Format = desc.Format;
        stagingDesc.SampleDesc.Count = 1;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device->CreateTexture2D(
                &stagingDesc, nullptr, staging.ReleaseAndGetAddressOf())) ||
            !staging) {
            return false;
        }
        stagingWidth = width;
        stagingHeight = height;
        stagingFormat = desc.Format;
        return true;
    }

    void publishFrame(std::shared_ptr<Frame> frame) {
        frame->sequence = ++nextSequence;
        {
            std::lock_guard<std::mutex> lock(mutex);
            while (queue.size() >= kFrameQueueCapacity) queue.pop_front();
            queue.push_back(std::move(frame));
        }
        cv.notify_all();
    }

    bool processFrame(
        const ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame>& frame,
        ABI::Windows::Graphics::SizeInt32& newPoolSize) {
        ABI::Windows::Graphics::SizeInt32 contentSize{};
        if (FAILED(frame->get_ContentSize(&contentSize))) return false;
        ComPtr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface> surface;
        if (FAILED(frame->get_Surface(surface.GetAddressOf())) || !surface) return false;
        ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
        if (FAILED(surface.As(&access)) || !access) return false;
        ComPtr<ID3D11Texture2D> source;
        if (FAILED(access->GetInterface(__uuidof(ID3D11Texture2D),
                                       reinterpret_cast<void**>(source.GetAddressOf()))) ||
            !source) {
            return false;
        }

        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM &&
            desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) {
            return false;
        }
        const int sourceWidth = static_cast<int>(desc.Width);
        const int sourceHeight = static_cast<int>(desc.Height);
        const int srcX = std::clamp(static_cast<int>(cropInMonitor.left), 0,
                                    std::max(0, sourceWidth - 1));
        const int srcY = std::clamp(static_cast<int>(cropInMonitor.top), 0,
                                    std::max(0, sourceHeight - 1));
        const int width = std::clamp(rectW(cropInMonitor), 1, sourceWidth - srcX);
        const int height = std::clamp(rectH(cropInMonitor), 1, sourceHeight - srcY);
        if (!ensureStaging(desc, width, height)) return false;

        D3D11_BOX box{
            static_cast<UINT>(srcX), static_cast<UINT>(srcY), 0,
            static_cast<UINT>(srcX + width), static_cast<UINT>(srcY + height), 1
        };
        context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, source.Get(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return false;
        }

        auto nextFrame = std::make_shared<Frame>();
        nextFrame->width = width;
        nextFrame->height = height;
        const size_t rowBytes = static_cast<size_t>(width) * 4;
        // 每帧整帧拷贝（对齐 snow-shot 的 SNOW_CAPTURE_WGC_UPDATE_MODE_COMPLETE_ONLY）。
        // 不再用脏矩形增量补丁：被 WDA_EXCLUDEFROMCAPTURE 排除的浮窗盖住的区域，
        // DWM 合成出的捕获表面本身就是黑的，且这块不产生脏区变化，
        // 增量补丁会一直沿用首帧的黑色 -> 长图出现黑条。
        nextFrame->bgra.resize(rowBytes * static_cast<size_t>(height));

        const uint8_t* sourceBase = static_cast<const uint8_t*>(mapped.pData);
        for (int y = 0; y < height; ++y) {
            const uint8_t* src = sourceBase + static_cast<size_t>(y) * mapped.RowPitch;
            uint8_t* dst = nextFrame->bgra.data() + static_cast<size_t>(y) * rowBytes;
            if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                std::memcpy(dst, src, rowBytes);
                auto* pixels = reinterpret_cast<uint32_t*>(dst);
                for (int x = 0; x < width; ++x) pixels[x] |= 0xFF000000u;
            } else {
                const uint8_t* srcPixel = src;
                uint32_t* dstPixel = reinterpret_cast<uint32_t*>(dst);
                for (int x = 0; x < width; ++x, srcPixel += 8) {
                    dstPixel[x] = convertHdrPixel(srcPixel, hdrConverter);
                }
            }
        }
        context->Unmap(staging.Get(), 0);

        publishFrame(std::move(nextFrame));
        if (contentSize.Width >= 16 && contentSize.Height >= 16 &&
            (contentSize.Width != poolSize.Width || contentSize.Height != poolSize.Height)) {
            newPoolSize = contentSize;
        }
        return true;
    }

    void run() {
        HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comInitialized = SUCCEEDED(comHr);
        running = true;
        int consecutiveFailures = 0;

        while (!stop.load()) {
            if (pauseRequested.load()) {
                std::unique_lock<std::mutex> lock(mutex);
                queue.clear();
                paused = true;
                pauseAck = true;
                cv.notify_all();
                cv.wait(lock, [&] { return !pauseRequested.load() || stop.load(); });
                paused = false;
                pauseAck = false;
                continue;
            }

            if (!framePool || !session) {
                bool created = false;
                for (int attempt = 0; attempt < 5 && !stop.load() && !pauseRequested.load();
                     ++attempt) {
                    if (createSession()) {
                        created = true;
                        break;
                    }
                    resetSession();
                    std::this_thread::sleep_for(std::chrono::milliseconds(100 * (attempt + 1)));
                }
                if (!created) {
                    if (!stop.load() && !pauseRequested.load()) {
                        setError(L"WGC 显示器采集会话创建失败");
                        break;
                    }
                    continue;
                }
                ready = true;
                cv.notify_all();
            }

            ComPtr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFrame> frame;
            HRESULT hr = framePool->TryGetNextFrame(frame.GetAddressOf());
            if (FAILED(hr)) {
                if (++consecutiveFailures >= 5) {
                    setError(L"WGC 显示器采集连续失败");
                    break;
                }
                resetSession();
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            if (!frame) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }

            ABI::Windows::Graphics::SizeInt32 newPoolSize{};
            if (!processFrame(frame, newPoolSize)) {
                if (++consecutiveFailures >= 5) {
                    setError(L"WGC 显示器帧处理失败");
                    break;
                }
            } else {
                consecutiveFailures = 0;
            }

            ComPtr<ABI::Windows::Foundation::IClosable> frameCloser;
            if (SUCCEEDED(frame.As(&frameCloser)) && frameCloser) frameCloser->Close();
            if (newPoolSize.Width >= 16 && newPoolSize.Height >= 16) {
                poolSize = newPoolSize;
                framePool->Recreate(
                    winrtDevice.Get(),
                    hdrActive
                        ? ABI::Windows::Graphics::DirectX::DirectXPixelFormat_R16G16B16A16Float
                        : ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
                    3, newPoolSize);
                staging.Reset();
                stagingWidth = stagingHeight = 0;
            }
        }

        running = false;
        ready = false;
        cv.notify_all();
        resetSession();
        resetDevice();
        if (comInitialized) CoUninitialize();
    }
};

WgcMonitorCapturer::WgcMonitorCapturer() : impl_(std::make_unique<Impl>()) {}
WgcMonitorCapturer::~WgcMonitorCapturer() { close(); }

bool WgcMonitorCapturer::init(HMONITOR monitor, RECT cropInMonitor, bool includeCursor,
                              std::wstring* outError) {
    close();
    if (!monitor || rectW(cropInMonitor) < 16 || rectH(cropInMonitor) < 16) {
        if (outError) *outError = L"WGC 显示器或选区参数无效";
        return false;
    }
    if (!winrtApis().ensureLoaded()) {
        if (outError) *outError = L"当前系统缺少 WGC/WinRT 接口";
        return false;
    }

    impl_->monitor = monitor;
    impl_->cropInMonitor = cropInMonitor;
    impl_->includeCursor = includeCursor;
    impl_->stop = false;
    impl_->running = false;
    impl_->ready = false;
    impl_->pauseRequested = false;
    impl_->paused = false;
    impl_->pauseAck = false;
    impl_->nextSequence = 0;
    impl_->consumedSequence = 0;
    impl_->error.clear();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->queue.clear();
    }

    impl_->worker = std::thread([impl = impl_.get()] { impl->run(); });
    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool started = impl_->cv.wait_for(
        lock, std::chrono::seconds(8), [&] { return impl_->ready.load() || !impl_->running.load(); });
    if (!started || !impl_->ready.load()) {
        std::wstring error = impl_->error.empty() ? L"WGC 显示器采集启动超时" : impl_->error;
        lock.unlock();
        close();
        if (outError) *outError = std::move(error);
        return false;
    }
    return true;
}

bool WgcMonitorCapturer::captureLatestFrameBgra(uint32_t* dstBgra, bool* outUpdated) {
    if (outUpdated) *outUpdated = false;
    if (!dstBgra || !impl_ || !impl_->running.load()) return false;
    std::shared_ptr<Impl::Frame> frame;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->queue.empty()) return false;
        frame = impl_->queue.back();
        impl_->queue.clear();
    }
    const bool updated = frame->sequence != impl_->consumedSequence;
    impl_->consumedSequence = frame->sequence;
    std::memcpy(dstBgra, frame->bgra.data(), frame->bgra.size());
    if (outUpdated) *outUpdated = updated;
    return true;
}

bool WgcMonitorCapturer::pause() {
    if (!impl_ || !impl_->running.load()) return false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pauseRequested = true;
        impl_->cv.notify_all();
    }
    std::unique_lock<std::mutex> lock(impl_->mutex);
    const bool acknowledged = impl_->cv.wait_for(
        lock, std::chrono::seconds(1),
        [&] { return impl_->pauseAck.load() || !impl_->running.load(); });
    return acknowledged && impl_->pauseAck.load() && impl_->running.load();
}

bool WgcMonitorCapturer::resume() {
    if (!impl_ || !impl_->running.load()) return false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pauseRequested = false;
        impl_->cv.notify_all();
    }
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->cv.wait_for(
        lock, std::chrono::milliseconds(500),
        [&] { return !impl_->paused.load() || !impl_->running.load(); });
    return impl_->running.load();
}

bool WgcMonitorCapturer::isActive() const {
    return impl_ && impl_->running.load() && impl_->ready.load();
}

void WgcMonitorCapturer::close() {
    if (!impl_) return;
    impl_->stop = true;
    impl_->pauseRequested = false;
    impl_->cv.notify_all();
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_->running = false;
    impl_->ready = false;
    impl_->paused = false;
    impl_->pauseAck = false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->queue.clear();
}

} // namespace yg
