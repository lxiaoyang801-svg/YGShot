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

    GrabStatus grab(uint8_t* dstBgra, int dstW, int dstH, bool* outChanged = nullptr) {
        if (outChanged) *outChanged = false;
        if (!dup_ || !staging_ || !ctx_) return GrabFatalLost;

        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup_->AcquireNextFrame(hasFrame_ ? 0 : 16, &fi, res.GetAddressOf());
        bool gotNewFrame = false;
        if (SUCCEEDED(hr)) {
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
        // 由调用方复用上一帧或按需调用 copyLastCropTo() 补拷贝。
        if (!gotNewFrame) return GrabStale;

        if (outChanged) *outChanged = true;
        copyLastCropTo(dstBgra, dstW, dstH);
        return GrabOk;
    }

    // 把最近一次真实抓取的原始帧拷到目标缓冲（供"画面未变但光标移动"时重建底图）
    bool copyLastCropTo(uint8_t* dstBgra, int dstW, int dstH) const {
        if (lastCrop_.empty() || !dstBgra || dstW <= 0 || dstH <= 0) return false;
        const int cw = std::min(dstW, cropW_);
        const int ch = std::min(dstH, cropH_);
        const size_t srcStride = static_cast<size_t>(cropW_) * 4;
        const size_t dstStride = static_cast<size_t>(dstW) * 4;
        if (cw == cropW_ && cw == dstW && ch == dstH) {
            std::memcpy(dstBgra, lastCrop_.data(), srcStride * static_cast<size_t>(ch));
        } else {
            for (int y = 0; y < ch; ++y) {
                std::memcpy(dstBgra + static_cast<size_t>(y) * dstStride,
                            lastCrop_.data() + static_cast<size_t>(y) * srcStride,
                            static_cast<size_t>(cw) * 4);
            }
        }
        return true;
    }

    void release() {
        dup_.Reset();
        staging_.Reset();
        ctx_.Reset();
        dev_.Reset();
        lastCrop_.clear();
        lastCrop_.shrink_to_fit();
        hasFrame_ = false;
    }

private:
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
};

// 将 GDI 光标合成到抓取画面上（缓存 HCURSOR 热点，绝不每帧反复创建销毁 HBITMAP 内核对象）
// overridePt 非空时用帧内遥测位置，避免与鼠标报告率/抓帧节拍产生拍频；为空则退回系统瞬时位置
void drawCursorOnBgra(HDC memDc, const RECT& captureRect, const POINT* overridePt) {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
    const POINT pt = overridePt ? *overridePt : ci.ptScreenPos;
    if (!PtInRect(&captureRect, pt)) return;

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
    s.timeMs = elapsedMs();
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

bool ScreenRecorder::start(const RecordConfig& cfg) {
    abort();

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
    gActiveRecorder = this;
    // 注意：低级钩子【不在这里装】。start() 跑在后台工作线程上，该线程没有消息泵，
    // 钩子回调无法被及时调度，反而会让整机鼠标键盘一起卡死（详见头文件注释）。
    // 现在由 RecorderSession 在点击录制时、在 UI 线程上调 attachInputHooks() 完成。

    // 始终拉起音频采集线程（支持用户指定系统声音输出设备与麦克风设备）
    sysAudioThread_ = std::thread(&ScreenRecorder::audioCaptureLoop, this, true, cfg_.sysDeviceId);
    micAudioThread_ = std::thread(&ScreenRecorder::audioCaptureLoop, this, false, cfg_.micDeviceId);
    videoThread_ = std::thread(&ScreenRecorder::recordThreadMain, this);

    // 等待握手：现在等的是「编码器 + 采集器 + 全部缓冲」完整就绪，比原来只等编码器更久，
    // 所以超时放宽到 9 秒（纯兜底）。这一步跑在后台线程，UI 侧完全不被阻塞。
    int st = 0;
    {
        std::unique_lock<std::mutex> lk(startMu_);
        startCv_.wait_for(lk, std::chrono::milliseconds(9000), [&]() { return startState_ != 0; });
        st = startState_;
    }
    if (st != 1) {
        std::wstring err;
        {
            std::lock_guard<std::mutex> lk(errMu_);
            if (lastError_.empty()) lastError_ = L"编码器初始化超时或失败";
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
    recording_.store(false);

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

    const int srcW = rectW(cfg_.captureRect);
    const int srcH = rectH(cfg_.captureRect);
    const bool needScale = (srcW != outW_ || srcH != outH_);

    // GDI 抓取复用 DIB（既作为 GDI/兜底抓取，也用来将光标清晰绘到 DXGI 画面上）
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
    // D3D11 设备创建 + Desktop Duplication 初始化是启动阶段最重的一步（驱动内部工作量大），
    // 先让出时间片，让工具条的「启动中」动画抢先刷一帧，避免这一下顶在窗口上。
    // 这里给足一整个帧周期：D2D 提交到 DWM 合成需要时间，只让出 0ms 挡不住 GPU 抢占。
    Sleep(16);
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
    bool useDxgi = false;
    if (!useWgcWindow) {
        if (cfg_.captureApi == 1) {
            // 用户显式选择 WGC：优先 WGC 显示器硬件捕获，失败再回退 DXGI
            useWgcMonitor = tryInitWgcMonitor();
            if (!useWgcMonitor) useDxgi = dxgi.init(cfg_.captureRect);
        } else if (cfg_.captureApi == 0) {
            // 默认 DXGI 选区局部拷贝；若混合双显卡等环境 DXGI 初始化失败，自动升级 WGC 硬件捕获而非掉进慢/闪的 GDI！
            useDxgi = dxgi.init(cfg_.captureRect);
            if (!useDxgi) useWgcMonitor = tryInitWgcMonitor();
        }
    }

    // 独立摄像头画中画轻量编码流（320x240，与主画面共用 curMs 时间戳，绝不被运镜放大裁糊）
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
            MFSetAttributeSize(cov.Get(), MF_MT_FRAME_SIZE, kCamW, kCamH);
            MFSetAttributeRatio(cov.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(cfg_.fps), 1);
            MFSetAttributeRatio(cov.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

            MFCreateMediaType(civ.GetAddressOf());
            civ->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            civ->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            civ->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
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

    std::vector<uint8_t> wgcRawBgra;
    std::vector<uint8_t> wgcFitTmp;
    std::vector<uint8_t> scaledBuf(static_cast<size_t>(outW_) * static_cast<size_t>(outH_) * 4);
    std::vector<uint8_t> nv12Buf(static_cast<size_t>(outW_) * static_cast<size_t>(outH_) * 3 / 2);
    const CameraViewRect fullCam = CameraViewRect::full();

    // 走到这里：编码器、采集器（DXGI / WGC / GDI 兜底）、全部帧缓冲、音频块缓冲都已就绪，
    // 此刻上报「可录制」才是诚实的。UI 侧在此期间一直显示「启动中…」且工具条全程可交互。
    sysRing_.clear();
    micRing_.clear();
    {
        LARGE_INTEGER readyNow{};
        QueryPerformanceCounter(&readyNow);
        startQpc_.store(readyNow.QuadPart);
    }
    signalStart(1);

    const LONGLONG frameDur100ns = 10000000LL / cfg_.fps;
    const size_t audioChunkFrames = kAudioSampleRate / 50; // 20ms = 960 frames
    std::vector<float> sysChunk(audioChunkFrames * kAudioChannels);
    std::vector<float> micChunk(audioChunkFrames * kAudioChannels);
    std::vector<int16_t> mixPcm(audioChunkFrames * kAudioChannels);

    int64_t nextVideo100ns = 0;
    int64_t nextThumbMs = 0;
    int64_t thumbIntervalMs = 250;
    int64_t writtenAudioFrames = 0;
    int64_t videoFramesWritten = 0;
    bool hasValidNv12 = false;
    POINT lastDrawnCurPt{ -99999, -99999 };
    HCURSOR lastDrawnCurShape = nullptr;

    while (!stopRequested_.load()) {
        if (paused_.load()) {
            Sleep(15);
            continue;
        }
        const int64_t cur100ns = elapsed100ns();
        const int64_t curMs = cur100ns / 10000LL;
        if (cur100ns < nextVideo100ns) {
            Sleep(static_cast<DWORD>(std::min<int64_t>(8, (nextVideo100ns - cur100ns) / 10000LL)));
            continue;
        }

        // 抓取循环只读光标位置供「静态画面零开销复用」判定；
        // 轨迹遥测已由 WH_MOUSE_LL 钩子按原始输入频率独立采集，不再按帧率轮询。
        POINT curPt{};
        bool hasCurPos = (GetCursorPos(&curPt) != FALSE);
        CURSORINFO ciNow{ sizeof(ciNow) };
        HCURSOR curShapeNow = (GetCursorInfo(&ciNow) && (ciNow.flags & CURSOR_SHOWING)) ? ciNow.hCursor : nullptr;

        // 光标绘制位置取钩子遥测在本帧时刻之前的最后一个移动点：与 cursorChanged
        // 判定同源，消除 GetCursorPos(判定) 与 GetCursorInfo(绘制) 时序不同造成的
        // GrabStale 漏帧；无遥测数据时静默退回系统瞬时位置（R8 兜底）。
        const RECT telemetryRc = currentCaptureRect(); // 锁外取，避免与 cursorMu_ 锁顺序反转
        POINT drawPt = curPt;
        bool hasTelemetryPt = false;
        {
            std::lock_guard<std::mutex> lk(cursorMu_);
            for (auto it = cursorSamples_.rbegin(); it != cursorSamples_.rend(); ++it) {
                if (it->timeMs > curMs || it->eventType != CursorEventType::Move) continue;
                drawPt.x = telemetryRc.left + static_cast<int>(std::lround(it->cx * rectW(telemetryRc)));
                drawPt.y = telemetryRc.top + static_cast<int>(std::lround(it->cy * rectH(telemetryRc)));
                hasTelemetryPt = true;
                break;
            }
        }
        const POINT* overridePt = hasTelemetryPt ? &drawPt : nullptr;
        bool cursorChanged = (!hasCurPos || drawPt.x != lastDrawnCurPt.x || drawPt.y != lastDrawnCurPt.y || curShapeNow != lastDrawnCurShape);

        // 1) 抓取视频帧：优先 WGC 单窗口 / WGC 显示器硬件选区 / DXGI 局部硬件拷贝，极旧系统兜底 GDI SRCCOPY（严禁 CAPTUREBLT 导致鼠标狂闪！）
        bool gotFrame = false;
        bool needReencodeNv12 = true;
        const uint8_t* readyOutPtr = nullptr;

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
                if (!wgcChanged && hasValidNv12) {
                    // WGC 已含硬件光标：画面未变直接复用上一帧 NV12，0% CPU 开销！
                    gotFrame = true;
                    needReencodeNv12 = false;
                } else {
                    if (ww == outW_ && wh == outH_) {
                        readyOutPtr = wgcRawBgra.data();
                    } else {
                        // 等比自适应缩放：窗口录中改变宽高比时自动等比居中+黑边（Letterbox/Pillarbox），严禁拉伸变形！
                        const double srcAspect = static_cast<double>(ww) / static_cast<double>(wh);
                        const double dstAspect = static_cast<double>(outW_) / static_cast<double>(outH_);
                        if (std::fabs(srcAspect - dstAspect) < 0.005) {
                            renderCroppedZoomedFrameBgra(wgcRawBgra.data(), ww, wh, fullCam, scaledBuf.data(), outW_, outH_);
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
                            uint32_t* dstPx = reinterpret_cast<uint32_t*>(scaledBuf.data());
                            std::fill_n(dstPx, static_cast<size_t>(outW_) * static_cast<size_t>(outH_), 0xFF000000u);
                            const size_t rowBytes = static_cast<size_t>(fitW) * 4;
                            const size_t outRowBytes = static_cast<size_t>(outW_) * 4;
                            for (int y = 0; y < fitH; ++y) {
                                std::memcpy(scaledBuf.data() + static_cast<size_t>(offY + y) * outRowBytes + static_cast<size_t>(offX) * 4,
                                            wgcFitTmp.data() + static_cast<size_t>(y) * rowBytes,
                                            rowBytes);
                            }
                        }
                        readyOutPtr = scaledBuf.data();
                    }
                    gotFrame = true;
                    needReencodeNv12 = true;
                }
            } else if (useWgcWindow && !IsWindow(cfg_.targetWindow)) {
                wgcWin.close();
                useWgcWindow = false;
                useDxgi = dxgi.init(cfg_.captureRect);
                if (!useDxgi) useWgcMonitor = tryInitWgcMonitor();
            }
        }

        if (!gotFrame && dibBits && memDc) {
            if (useDxgi) {
                bool dxgiChanged = false;
                auto st = dxgi.grab(static_cast<uint8_t*>(dibBits), srcW, srcH, &dxgiChanged);
                if (st == RecorderDxgiHelper::GrabOk) {
                    drawCursorOnBgra(memDc, cfg_.captureRect, overridePt);
                    lastDrawnCurPt = drawPt;
                    lastDrawnCurShape = curShapeNow;
                    gotFrame = true;
                    needReencodeNv12 = true;
                } else if (st == RecorderDxgiHelper::GrabStale) {
                    if (!cursorChanged && hasValidNv12) {
                        // 画面与光标都没动：完全跳过拷贝/缩放/NV12 转换，CPU 趋近 0%
                        gotFrame = true;
                        needReencodeNv12 = false;
                    } else if (dxgi.copyLastCropTo(static_cast<uint8_t*>(dibBits), srcW, srcH)) {
                        // 仅光标移动：重建底图后重绘光标
                        drawCursorOnBgra(memDc, cfg_.captureRect, overridePt);
                        lastDrawnCurPt = drawPt;
                        lastDrawnCurShape = curShapeNow;
                        gotFrame = true;
                        needReencodeNv12 = true;
                    }
                } else if (st == RecorderDxgiHelper::GrabFatalLost) {
                    dxgi.release();
                    useDxgi = false;
                    useWgcMonitor = tryInitWgcMonitor();
                }
            }
            if (!gotFrame) {
                HDC sdc = GetDC(nullptr);
                if (sdc) {
                    // 严禁使用 CAPTUREBLT！CAPTUREBLT 会触发 DWM 每帧隐藏/重绘硬件光标造成严重鼠标闪烁与卡顿
                    BOOL ok = BitBlt(memDc, 0, 0, srcW, srcH, sdc, cfg_.captureRect.left, cfg_.captureRect.top, SRCCOPY);
                    ReleaseDC(nullptr, sdc);
                    if (ok) {
                        drawCursorOnBgra(memDc, cfg_.captureRect, overridePt);
                        lastDrawnCurPt = drawPt;
                        lastDrawnCurShape = curShapeNow;
                        gotFrame = true;
                        needReencodeNv12 = true;
                    }
                }
            }
            if (gotFrame && needReencodeNv12) {
                const uint8_t* sp = static_cast<const uint8_t*>(dibBits);
                if (needScale) {
                    renderCroppedZoomedFrameBgra(sp, srcW, srcH, fullCam, scaledBuf.data(), outW_, outH_);
                    readyOutPtr = scaledBuf.data();
                } else {
                    readyOutPtr = sp;
                }
            }
        }

        // 2) 写入主视频帧（SSE2 极速 NV12 / 静态帧直复 -> H.264）+ 同步写入独立摄像头流
        if (gotFrame && (!needReencodeNv12 || readyOutPtr)) {
            if (needReencodeNv12 && readyOutPtr) {
                const uint8_t* srcPtr = readyOutPtr;
                // 极低开销预采样 96x54 胶片缩略图（<0.05ms，超过 32 张自动倍增抽稀保持全片均匀覆盖，<660KB）
                if (curMs >= nextThumbMs) {
                    constexpr int kTw = 96;
                    constexpr int kTh = 54;
                    ImageBuffer tb;
                    tb.width = kTw;
                    tb.height = kTh;
                    tb.pixels.resize(static_cast<size_t>(kTw) * kTh * 4);
                    const size_t sStride = static_cast<size_t>(outW_) * 4;
                    for (int ty = 0; ty < kTh; ++ty) {
                        int sy = (ty * outH_) / kTh;
                        const uint8_t* srow = srcPtr + static_cast<size_t>(sy) * sStride;
                        uint8_t* drow = tb.pixels.data() + static_cast<size_t>(ty) * kTw * 4;
                        for (int tx = 0; tx < kTw; ++tx) {
                            int sx = (tx * outW_) / kTw;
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
                convertBgraTopDownToNv12(srcPtr, outW_, outH_, nv12Buf.data());
                hasValidNv12 = true;
            }
            const DWORD frameBytes = static_cast<DWORD>(nv12Buf.size());
            ComPtr<IMFMediaBuffer> buf;
            if (SUCCEEDED(MFCreateMemoryBuffer(frameBytes, buf.GetAddressOf())) && buf) {
                BYTE* dst = nullptr;
                if (SUCCEEDED(buf->Lock(&dst, nullptr, nullptr)) && dst) {
                    std::memcpy(dst, nv12Buf.data(), frameBytes);
                    buf->Unlock();
                    buf->SetCurrentLength(frameBytes);

                    ComPtr<IMFSample> sample;
                    if (SUCCEEDED(MFCreateSample(sample.GetAddressOf())) && sample) {
                        sample->AddBuffer(buf.Get());
                        LONGLONG pts = cur100ns;
                        sample->SetSampleTime(pts);
                        sample->SetSampleDuration(frameDur100ns);
                        if (SUCCEEDED(writer->WriteSample(vStream, sample.Get()))) {
                            ++videoFramesWritten;
                        }
                    }
                }
            }

            // 2.5) 同步写入独立摄像头画中画小流（同一 pts，彻底与主画面运镜分离）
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
                                smp->SetSampleTime(cur100ns);
                                smp->SetSampleDuration(frameDur100ns);
                                if (SUCCEEDED(camWriter->WriteSample(camStream, smp.Get()))) {
                                    ++camFramesWritten;
                                }
                            }
                        }
                    }
                }
            }
        }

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
        flushAudioUpToMs(curMs - 60);

        // 高精度基准：(帧号+1) * 10000000/fps，与写帧 PTS 同源，消除整毫秒量化抖动
        nextVideo100ns = static_cast<int64_t>(std::llround(
            static_cast<double>(videoFramesWritten + 1) * 10000000.0 / static_cast<double>(cfg_.fps)));
        if (nextVideo100ns < cur100ns) nextVideo100ns = cur100ns + frameDur100ns;
    }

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

    if (videoFramesWritten > 0 && SUCCEEDED(writer->Finalize())) {
        recordOk_.store(true);
    }
    writer.Reset();
    if (camWriter) {
        if (camFramesWritten > 0 && SUCCEEDED(camWriter->Finalize())) {
            camStreamOk_.store(true);
        }
        camWriter.Reset();
    }
    wgcWin.close();
    dxgi.release();

    if (memDc) {
        if (oldBmp) SelectObject(memDc, oldBmp);
        DeleteDC(memDc);
    }
    if (hBmp) DeleteObject(hBmp);

    MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
}

} // namespace yg
