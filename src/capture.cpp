#include "capture.h"
#include "dxgi_capture.h"
#include "selection_region.h"
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>

namespace yg {

bool captureVirtualScreenGdi(RECT& outVirtualBounds, ImageBuffer& outImage) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 0 || vh <= 0) return false;

    outVirtualBounds = RECT{ vx, vy, vx + vw, vy + vh };

    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return false;
    HDC memDC = CreateCompatibleDC(screenDC);
    if (!memDC) {
        ReleaseDC(nullptr, screenDC);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = vw;
    bmi.bmiHeader.biHeight = -vh; // 自顶向下
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP hBmp = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (!hBmp || !dibBits) {
        DeleteDC(memDC);
        ReleaseDC(nullptr, screenDC);
        return false;
    }

    HGDIOBJ oldBmp = SelectObject(memDC, hBmp);
    // 优先使用 SRCCOPY|CAPTUREBLT 捕获分层窗口，若遇受保护窗口返回拒绝访问则自动回退纯 SRCCOPY
    BOOL ok = BitBlt(memDC, 0, 0, vw, vh, screenDC, vx, vy, SRCCOPY | CAPTUREBLT);
    if (!ok) {
        ok = BitBlt(memDC, 0, 0, vw, vh, screenDC, vx, vy, SRCCOPY);
    }
    SelectObject(memDC, oldBmp);

    if (ok) {
        outImage.width = vw;
        outImage.height = vh;
        const size_t pixelCount = static_cast<size_t>(vw) * static_cast<size_t>(vh);
        outImage.pixels.resize(pixelCount * 4);
        // 一次遍历完成拷贝 + Alpha=255 向量化赋值（相比 memcpy + 逐字节写省一半内存带宽）
        const auto* src32 = static_cast<const uint32_t*>(dibBits);
        auto* dst32 = reinterpret_cast<uint32_t*>(outImage.pixels.data());
        for (size_t i = 0; i < pixelCount; ++i) {
            dst32[i] = src32[i] | 0xFF000000u;
        }
    }

    DeleteObject(hBmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
    return ok != FALSE;
}

bool captureVirtualScreen(RECT& outVirtualBounds, ImageBuffer& outImage, bool requireFreshFrame) {
    if (DxgiCapturer::instance().captureVirtualScreen(outVirtualBounds, outImage, requireFreshFrame)) {
        return true;
    }
    return captureVirtualScreenGdi(outVirtualBounds, outImage);
}

namespace {

struct EnumCtx {
    RECT virtualBounds;
    const std::vector<HWND>* exclude = nullptr;
    std::vector<WindowCandidate> out;
};

BOOL CALLBACK enumWinProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;

    // 只跳过调用方指定的自身浮层（截图/录像遮罩、工具条）；同进程的普通窗口照常参与
    if (ctx->exclude) {
        for (HWND e : *ctx->exclude) {
            if (e && e == hwnd) return TRUE;
        }
    }

    // 排除 UWP 隐藏（Cloaked）窗口
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return TRUE;
    }

    // 排除桌面壁纸宿主类，保留任务栏和普通窗口可选
    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
    if (lstrcmpiW(cls, L"Progman") == 0 || lstrcmpiW(cls, L"WorkerW") == 0) {
        return TRUE;
    }

    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        if (!GetWindowRect(hwnd, &rc)) return TRUE;
    }

    // 裁剪到虚拟桌面范围并转为相对坐标
    RECT clipped{};
    if (!IntersectRect(&clipped, &rc, &ctx->virtualBounds)) return TRUE;
    if (rectW(clipped) < 16 || rectH(clipped) < 16) return TRUE;

    OffsetRect(&clipped, -ctx->virtualBounds.left, -ctx->virtualBounds.top);
    ctx->out.push_back(WindowCandidate{ clipped, hwnd });
    return TRUE;
}

thread_local IWICImagingFactory* tlWicFactory = nullptr;

IWICImagingFactory* currentThreadWic() {
    if (tlWicFactory) return tlWicFactory;
    return gfx().init() ? gfx().wic.Get() : nullptr;
}

class BackgroundIoQueue {
public:
    static BackgroundIoQueue& instance() {
        static BackgroundIoQueue inst;
        return inst;
    }

    ~BackgroundIoQueue() {
        flushAndShutdown();
    }

    void enqueue(std::function<void()> task) {
        if (!task) return;
        bool runSync = false;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (stopping_) {
                runSync = true;
            } else {
                if (!worker_.joinable()) {
                    worker_ = std::thread([this]() { runLoop(); });
                }
                tasks_.push_back(std::move(task));
                cv_.notify_one();
            }
        }
        if (runSync) {
            // 若已在退出清理阶段，在锁外同步兜底执行以免丢失用户刚点的保存或自死锁
            task();
        }
    }

    void flushAndShutdown() {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lock(mtx_);
            stopping_ = true;
            cv_.notify_all();
            if (worker_.joinable()) {
                toJoin = std::move(worker_);
            }
        }
        if (toJoin.joinable()) {
            toJoin.join();
        }
    }

private:
    void runLoop() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ComPtr<IWICImagingFactory> localWic;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&localWic)))) {
            tlWicFactory = localWic.Get();
        }

        while (true) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(mtx_);
                cv_.wait(lock, [&]() { return stopping_ || !tasks_.empty(); });
                if (tasks_.empty()) {
                    if (stopping_) break;
                    continue;
                }
                job = std::move(tasks_.front());
                tasks_.pop_front();
            }
            if (job) {
                try {
                    job();
                } catch (...) {
                }
            }
        }

        tlWicFactory = nullptr;
        localWic.Reset();
        if (SUCCEEDED(hr)) CoUninitialize();
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> tasks_;
    std::thread worker_;
    bool stopping_ = false;
};

bool encodeImageToWicStream(const ImageBuffer& img, REFGUID containerFormat, IStream* stream) {
    auto* wic = currentThreadWic();
    if (img.empty() || !wic) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(wic->CreateEncoder(containerFormat, nullptr, &encoder))) return false;
    if (FAILED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(encoder->CreateNewFrame(&frame, &props))) return false;

    // 关键提速：PNG 禁用默认的 5 路自适应滤波试探，改为 WICPngFilterSub，编码提速 3~5 倍且压缩率仍优秀
    if (props) {
        if (IsEqualGUID(containerFormat, GUID_ContainerFormatPng)) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"FilterOption");
            VARIANT var{};
            VariantInit(&var);
            var.vt = VT_UI1;
            var.bVal = static_cast<BYTE>(WICPngFilterSub);
            props->Write(1, &opt, &var);
        } else if (IsEqualGUID(containerFormat, GUID_ContainerFormatJpeg)) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT var{};
            VariantInit(&var);
            var.vt = VT_R4;
            var.fltVal = 0.90f;
            props->Write(1, &opt, &var);
        }
    }

    if (FAILED(frame->Initialize(props.Get()))) return false;
    if (FAILED(frame->SetSize(static_cast<UINT>(img.width), static_cast<UINT>(img.height)))) return false;

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (FAILED(frame->SetPixelFormat(&fmt))) return false;

    if (IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA)) {
        // BMP 不支持常规工具直接预览透明底，仅 PNG 原样保留 32bpp BGRA 透明通道
        const ImageBuffer* writeSrc = &img;
        ImageBuffer flattened;
        if (!IsEqualGUID(containerFormat, GUID_ContainerFormatPng) && imageHasTransparency(img)) {
            flattened = flattenAlphaOnWhite(img);
            writeSrc = &flattened;
        }
        if (FAILED(frame->WritePixels(static_cast<UINT>(writeSrc->height), static_cast<UINT>(writeSrc->stride()),
                                      static_cast<UINT>(writeSrc->pixels.size()),
                                      const_cast<BYTE*>(writeSrc->pixels.data())))) {
            return false;
        }
    } else {
        // JPEG 等不支持 Alpha 的格式：透明像素先混合纯白底，再经 WIC 格式转换器转 24bpp BGR
        ImageBuffer flattened = imageHasTransparency(img) ? flattenAlphaOnWhite(img) : ImageBuffer{};
        const ImageBuffer& writeSrc = flattened.empty() ? img : flattened;
        ComPtr<IWICBitmap> srcBmp;
        if (FAILED(wic->CreateBitmapFromMemory(static_cast<UINT>(writeSrc.width), static_cast<UINT>(writeSrc.height),
                                               GUID_WICPixelFormat32bppBGRA, static_cast<UINT>(writeSrc.stride()),
                                               static_cast<UINT>(writeSrc.pixels.size()),
                                               const_cast<BYTE*>(writeSrc.pixels.data()), &srcBmp))) {
            return false;
        }
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(wic->CreateFormatConverter(&conv))) return false;
        if (FAILED(conv->Initialize(srcBmp.Get(), fmt, WICBitmapDitherTypeNone, nullptr, 0.0,
                                    WICBitmapPaletteTypeCustom))) {
            return false;
        }
        if (FAILED(frame->WriteSource(conv.Get(), nullptr))) return false;
    }

    if (FAILED(frame->Commit())) return false;
    return SUCCEEDED(encoder->Commit());
}

} // namespace

std::vector<WindowCandidate> enumerateTopWindows(const RECT& virtualBounds,
                                                 const std::vector<HWND>& exclude) {
    EnumCtx ctx{};
    ctx.virtualBounds = virtualBounds;
    ctx.exclude = &exclude;
    EnumWindows(enumWinProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.out;
}

ImageBuffer cropImage(const ImageBuffer& src, const RECT& rc) {
    ImageBuffer out;
    if (src.empty()) return out;
    int x0 = std::clamp<int>(rc.left, 0, src.width);
    int y0 = std::clamp<int>(rc.top, 0, src.height);
    int x1 = std::clamp<int>(rc.right, x0, src.width);
    int y1 = std::clamp<int>(rc.bottom, y0, src.height);
    int w = x1 - x0;
    int h = y1 - y0;
    if (w <= 0 || h <= 0) return out;

    out.width = w;
    out.height = h;
    out.pixels.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = src.pixels.data() + (static_cast<size_t>(y0 + y) * src.width + x0) * 4;
        uint8_t* d = out.pixels.data() + static_cast<size_t>(y) * w * 4;
        std::memcpy(d, s, static_cast<size_t>(w) * 4);
    }
    return out;
}

bool copyImageToClipboard(HWND owner, const ImageBuffer& img) {
    if (img.empty()) return false;

    const bool hasAlpha = imageHasTransparency(img);
    ImageBuffer dibFlat = hasAlpha ? flattenAlphaOnWhite(img) : ImageBuffer{};
    const ImageBuffer& dibSrc = hasAlpha ? dibFlat : img;

    // 1. 准备 CF_DIB (标准自底向上 32bpp BI_RGB；含透明像素时以白底兜底，避免老软件粘出黑底)
    const size_t pixelBytes = static_cast<size_t>(dibSrc.width) * dibSrc.height * 4;
    HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixelBytes);
    if (!hDib) return false;
    auto* dst = static_cast<uint8_t*>(GlobalLock(hDib));
    if (!dst) {
        GlobalFree(hDib);
        return false;
    }
    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(bih);
    bih.biWidth = dibSrc.width;
    bih.biHeight = dibSrc.height; // 正数 = 自底向上
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = static_cast<DWORD>(pixelBytes);
    std::memcpy(dst, &bih, sizeof(bih));

    uint8_t* dibPixels = dst + sizeof(bih);
    const size_t rowBytes = static_cast<size_t>(dibSrc.width) * 4;
    for (int y = 0; y < dibSrc.height; ++y) {
        const uint8_t* srcRow = dibSrc.pixels.data() + static_cast<size_t>(dibSrc.height - 1 - y) * rowBytes;
        std::memcpy(dibPixels + static_cast<size_t>(y) * rowBytes, srcRow, rowBytes);
    }
    GlobalUnlock(hDib);

    // 2. 同步附加真透明 PNG 流（含透明像素的异形图放宽至 1600 万像素以确保微信/PS/Word 粘出真透明）
    HGLOBAL hPng = nullptr;
    const size_t totalPixels = static_cast<size_t>(img.width) * static_cast<size_t>(img.height);
    const size_t pngLimit = hasAlpha ? 16000000ull : 2500000ull;
    if (totalPixels <= pngLimit) {
        ComPtr<IStream> memStream;
        if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, FALSE, &memStream))) {
            if (encodeImageToWicStream(img, GUID_ContainerFormatPng, memStream.Get())) {
                GetHGlobalFromStream(memStream.Get(), &hPng);
            }
        }
    }

    if (!OpenClipboard(owner)) {
        GlobalFree(hDib);
        if (hPng) GlobalFree(hPng);
        return false;
    }
    EmptyClipboard();
    bool dibOk = (SetClipboardData(CF_DIB, hDib) != nullptr);
    if (!dibOk) {
        GlobalFree(hDib);
    }
    bool pngOk = false;
    if (hPng) {
        UINT pngFmt = RegisterClipboardFormatW(L"PNG");
        pngOk = (pngFmt != 0 && SetClipboardData(pngFmt, hPng) != nullptr);
        if (!pngOk) {
            GlobalFree(hPng);
        }
    }
    CloseClipboard();
    return dibOk || pngOk;
}

bool copyTextToClipboard(HWND owner, const std::wstring& text) {
    if (text.empty()) return false;
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) return false;
    void* ptr = GlobalLock(hMem);
    if (!ptr) {
        GlobalFree(hMem);
        return false;
    }
    std::memcpy(ptr, text.c_str(), bytes);
    GlobalUnlock(hMem);

    if (!OpenClipboard(owner)) {
        GlobalFree(hMem);
        return false;
    }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
        GlobalFree(hMem);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

bool saveImageToFile(const std::wstring& path, const ImageBuffer& img) {
    auto* wic = currentThreadWic();
    if (img.empty() || path.empty() || !wic) return false;

    const wchar_t* ext = PathFindExtensionW(path.c_str());
    GUID container = GUID_ContainerFormatPng;
    if (ext && (_wcsicmp(ext, L".jpg") == 0 || _wcsicmp(ext, L".jpeg") == 0)) {
        container = GUID_ContainerFormatJpeg;
    } else if (ext && _wcsicmp(ext, L".bmp") == 0) {
        container = GUID_ContainerFormatBmp;
    }

    ComPtr<IWICStream> stream;
    if (FAILED(wic->CreateStream(&stream))) return false;
    if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    return encodeImageToWicStream(img, container, stream.Get());
}

void enqueueBackgroundIo(std::function<void()> task) {
    BackgroundIoQueue::instance().enqueue(std::move(task));
}

void flushBackgroundIo() {
    BackgroundIoQueue::instance().flushAndShutdown();
}

bool loadImageFromFile(const std::wstring& path, ImageBuffer& outImg) {
    if (path.empty() || !gfx().init()) return false;
    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(gfx().wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnLoad, &dec))) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(gfx().wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    if (static_cast<uint64_t>(w) * h > kMaxImagePixels) return false; // 病态尺寸直接拒绝，避免 GB 级分配崩掉进程
    outImg.width = static_cast<int>(w);
    outImg.height = static_cast<int>(h);
    outImg.pixels.resize(static_cast<size_t>(w) * h * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(w * 4),
                                      static_cast<UINT>(outImg.pixels.size()), outImg.pixels.data()));
}

bool loadImageFromPngResource(int resId, ImageBuffer& outImg) {
    if (!gfx().init()) return false;
    HRSRC res = FindResourceW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(resId), MAKEINTRESOURCEW(10) /*RT_RCDATA*/);
    if (!res) return false;
    const DWORD size = SizeofResource(GetModuleHandleW(nullptr), res);
    HGLOBAL mem = LoadResource(GetModuleHandleW(nullptr), res);
    if (size == 0 || !mem) return false;
    const void* data = LockResource(mem);
    if (!data) return false;

    // CreateStreamOnHGlobal(TRUE) 让流自己复制一份数据，EXE 资源内存无需长期锁定
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf())) || !stream) return false;
    ULONG written = 0;
    if (FAILED(stream->Write(data, size, &written)) || written != size) return false;
    LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);

    ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(gfx().wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad,
                                                  dec.GetAddressOf())) || !dec) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, frame.GetAddressOf())) || !frame) return false;
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(gfx().wic->CreateFormatConverter(conv.GetAddressOf())) || !conv) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    if (static_cast<uint64_t>(w) * h > kMaxImagePixels) return false; // 病态尺寸直接拒绝，避免 GB 级分配崩掉进程
    outImg.width = static_cast<int>(w);
    outImg.height = static_cast<int>(h);
    outImg.pixels.resize(static_cast<size_t>(w) * h * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(w * 4),
                                      static_cast<UINT>(outImg.pixels.size()), outImg.pixels.data()));
}

bool pickSaveImagePath(HWND owner, std::wstring& outPath) {
    std::time_t now = std::time(nullptr);
    std::tm tmNow{};
    localtime_s(&tmNow, &now);
    wchar_t fileName[MAX_PATH]{};
    swprintf_s(fileName, L"YGShot_%04d%02d%02d_%02d%02d%02d.png",
               tmNow.tm_year + 1900, tmNow.tm_mon + 1, tmNow.tm_mday,
               tmNow.tm_hour, tmNow.tm_min, tmNow.tm_sec);

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"PNG 图片 (*.png)\0*.png\0JPEG 图片 (*.jpg)\0*.jpg\0BMP 位图 (*.bmp)\0*.bmp\0";
    ofn.lpstrFile = fileName;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrDefExt = L"png";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (!GetSaveFileNameW(&ofn)) return false;
    outPath = fileName;
    return true;
}

bool saveImageWithDialog(HWND owner, const ImageBuffer& img, std::wstring* outPath) {
    if (img.empty()) return false;
    std::wstring fileName;
    if (!pickSaveImagePath(owner, fileName)) return false;
    if (!saveImageToFile(fileName, img)) return false;
    if (outPath) *outPath = std::move(fileName);
    return true;
}

namespace {

bool decodeWicStreamToBuffer(IStream* stream, ImageBuffer& outImg) {
    if (!gfx().init()) return false;
    auto* wic = gfx().wic.Get();
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder)))
        return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return false;

    UINT w = 0, h = 0;
    if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0) return false;
    if (static_cast<uint64_t>(w) * h > kMaxImagePixels) return false; // 病态尺寸直接拒绝，避免 GB 级分配崩掉进程
    outImg.width = static_cast<int>(w);
    outImg.height = static_cast<int>(h);
    outImg.pixels.resize(static_cast<size_t>(w) * h * 4);
    return SUCCEEDED(conv->CopyPixels(nullptr, static_cast<UINT>(w * 4),
                                      static_cast<UINT>(outImg.pixels.size()), outImg.pixels.data()));
}

bool renderTextCard(const std::wstring& text, ImageBuffer& outImg) {
    if (text.empty() || !gfx().init()) return false;

    std::wstring trimmed = text;
    if (trimmed.size() > 4000) {
        trimmed.resize(4000);
        trimmed += L"...";
    }

    ComPtr<IDWriteTextFormat> fmt;
    if (FAILED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                                              DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                              DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"zh-CN", &fmt)))
        return false;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);

    constexpr float kMaxW = 680.0f;
    constexpr float kMaxH = 900.0f;
    constexpr float kPad = 18.0f;

    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(gfx().dwrite->CreateTextLayout(trimmed.c_str(), static_cast<UINT32>(trimmed.size()),
                                              fmt.Get(), kMaxW, kMaxH, &layout)))
        return false;

    DWRITE_TEXT_METRICS tm{};
    if (FAILED(layout->GetMetrics(&tm))) return false;

    const int w = std::clamp<int>(static_cast<int>(std::ceil(tm.widthIncludingTrailingWhitespace + kPad * 2)), 120, 720);
    const int h = std::clamp<int>(static_cast<int>(std::ceil(tm.height + kPad * 2)), 48, 940);

    ComPtr<IWICBitmap> wicBmp;
    if (FAILED(gfx().wic->CreateBitmap(static_cast<UINT>(w), static_cast<UINT>(h),
                                       GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wicBmp)))
        return false;

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(gfx().d2d->CreateWicBitmapRenderTarget(wicBmp.Get(), props, &rt))) return false;

    ComPtr<ID2D1SolidColorBrush> textBrush, borderBrush;
    rt->CreateSolidColorBrush(D2D1::ColorF(0x1E293B), &textBrush);
    rt->CreateSolidColorBrush(D2D1::ColorF(0xCBD5E1), &borderBrush);

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0xFFFDF8));
    rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, static_cast<float>(w) - 0.5f, static_cast<float>(h) - 0.5f),
                      borderBrush.Get(), 1.0f);
    rt->DrawTextLayout(D2D1::Point2F(kPad, kPad), layout.Get(), textBrush.Get());
    if (FAILED(rt->EndDraw())) return false;

    outImg.width = w;
    outImg.height = h;
    outImg.pixels.resize(static_cast<size_t>(w) * h * 4);
    WICRect lockRect{ 0, 0, w, h };
    return SUCCEEDED(wicBmp->CopyPixels(&lockRect, static_cast<UINT>(w * 4),
                                        static_cast<UINT>(outImg.pixels.size()), outImg.pixels.data()));
}

} // namespace

bool readClipboardImageOrText(ImageBuffer& outImg) {
    if (!OpenClipboard(nullptr)) return false;

    // 1. 优先尝试 PNG 格式
    UINT pngFmt = RegisterClipboardFormatW(L"PNG");
    if (pngFmt && IsClipboardFormatAvailable(pngFmt)) {
        HANDLE h = GetClipboardData(pngFmt);
        if (h) {
            size_t sz = GlobalSize(h);
            void* p = GlobalLock(h);
            if (p && sz > 0) {
                HGLOBAL copy = GlobalAlloc(GMEM_MOVEABLE, sz);
                if (copy) {
                    void* dst = GlobalLock(copy);
                    if (dst) {
                        std::memcpy(dst, p, sz);
                        GlobalUnlock(copy);
                    }
                    ComPtr<IStream> st;
                    if (dst && SUCCEEDED(CreateStreamOnHGlobal(copy, TRUE, &st))) {
                        if (decodeWicStreamToBuffer(st.Get(), outImg)) {
                            GlobalUnlock(h);
                            CloseClipboard();
                            return true;
                        }
                    } else {
                        GlobalFree(copy);
                    }
                }
                GlobalUnlock(h);
            }
        }
    }

    // 2. 尝试 CF_BITMAP（通过 GDI 转为 32bpp BGRA，兼容 CF_DIB / CF_DIBV5）
    if (IsClipboardFormatAvailable(CF_BITMAP)) {
        auto hBmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
        BITMAP bm{};
        if (hBmp && GetObjectW(hBmp, sizeof(bm), &bm) > 0 && bm.bmWidth > 0 && bm.bmHeight > 0 &&
            static_cast<uint64_t>(bm.bmWidth) * bm.bmHeight <= kMaxImagePixels) {
            HDC hdc = GetDC(nullptr);
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = bm.bmWidth;
            bmi.bmiHeader.biHeight = -bm.bmHeight;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            outImg.width = bm.bmWidth;
            outImg.height = bm.bmHeight;
            outImg.pixels.resize(static_cast<size_t>(bm.bmWidth) * bm.bmHeight * 4);
            int lines = GetDIBits(hdc, hBmp, 0, static_cast<UINT>(bm.bmHeight), outImg.pixels.data(), &bmi, DIB_RGB_COLORS);
            ReleaseDC(nullptr, hdc);
            if (lines > 0) {
                // 检查全零 Alpha 场景（很多 GDI 位图不含有效 Alpha）
                bool anyAlpha = false;
                for (size_t i = 3; i < outImg.pixels.size(); i += 4) {
                    if (outImg.pixels[i] != 0) { anyAlpha = true; break; }
                }
                if (!anyAlpha) {
                    for (size_t i = 3; i < outImg.pixels.size(); i += 4) outImg.pixels[i] = 255;
                }
                CloseClipboard();
                return true;
            }
            outImg.reset();
        }
    }

    // 3. 尝试纯文本 -> 渲染为文本贴图卡片
    std::wstring clipText;
    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const size_t maxW = std::min<size_t>(GlobalSize(h) / sizeof(wchar_t), 4096);
            const auto* s = static_cast<const wchar_t*>(GlobalLock(h));
            if (s) {
                clipText.assign(s, wcsnlen(s, maxW));
                GlobalUnlock(h);
            }
        }
    }
    CloseClipboard();

    if (!clipText.empty()) {
        return renderTextCard(clipText, outImg);
    }
    return false;
}

} // namespace yg
