#include "pin.h"
#include "lang.h"
#include "settings.h"
#include "selection_region.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include "ocr_overlay_layer.h"
#include "translate_worker.h"
#include "translate_online.h"
#include "qr_scanner.h"
#include <windowsx.h>
#include <thread>

namespace yg {

namespace {

constexpr wchar_t kPinClass[] = L"YGShot_PinWindow";
constexpr wchar_t kPinOrigClass[] = L"YGShot_PinOrigPreview";
constexpr UINT WM_PIN_OCR_DONE       = WM_APP + 202;
constexpr UINT WM_PIN_TRANSLATE_DONE = WM_APP + 203;
constexpr UINT_PTR kTimerZoomHud     = 1;

// 2x 盒式平均降采样（支持真预乘 Alpha，既消除不透明长图文字锯齿，也保证透明异形图缩小无黑边）
ImageBuffer downsample2xBox(const ImageBuffer& src) {
    ImageBuffer dst;
    if (src.empty() || src.width < 2 || src.height < 2) return dst;
    dst.width = std::max(1, src.width / 2);
    dst.height = std::max(1, src.height / 2);
    dst.pixels.resize(static_cast<size_t>(dst.width) * static_cast<size_t>(dst.height) * 4);
    for (int y = 0; y < dst.height; ++y) {
        int sy0 = y * 2;
        int sy1 = std::min(src.height - 1, sy0 + 1);
        const uint8_t* r0 = src.pixels.data() + static_cast<size_t>(sy0) * src.width * 4;
        const uint8_t* r1 = src.pixels.data() + static_cast<size_t>(sy1) * src.width * 4;
        uint8_t* out = dst.pixels.data() + static_cast<size_t>(y) * dst.width * 4;
        for (int x = 0; x < dst.width; ++x) {
            int sx0 = (x * 2) * 4;
            int sx1 = std::min(src.width - 1, x * 2 + 1) * 4;
            const uint32_t a0 = r0[sx0 + 3], a1 = r0[sx1 + 3], a2 = r1[sx0 + 3], a3 = r1[sx1 + 3];
            const uint32_t aSum = a0 + a1 + a2 + a3;
            if (aSum == 1020u) {
                out[x * 4 + 0] = static_cast<uint8_t>((r0[sx0 + 0] + r0[sx1 + 0] + r1[sx0 + 0] + r1[sx1 + 0] + 2) >> 2);
                out[x * 4 + 1] = static_cast<uint8_t>((r0[sx0 + 1] + r0[sx1 + 1] + r1[sx0 + 1] + r1[sx1 + 1] + 2) >> 2);
                out[x * 4 + 2] = static_cast<uint8_t>((r0[sx0 + 2] + r0[sx1 + 2] + r1[sx0 + 2] + r1[sx1 + 2] + 2) >> 2);
                out[x * 4 + 3] = 255;
            } else if (aSum == 0u) {
                out[x * 4 + 0] = 0;
                out[x * 4 + 1] = 0;
                out[x * 4 + 2] = 0;
                out[x * 4 + 3] = 0;
            } else {
                // 按 Alpha 加权平均直通色值，保证后续无论是直通使用还是预乘上传都无黑边
                const uint32_t bSum = r0[sx0 + 0] * a0 + r0[sx1 + 0] * a1 + r1[sx0 + 0] * a2 + r1[sx1 + 0] * a3;
                const uint32_t gSum = r0[sx0 + 1] * a0 + r0[sx1 + 1] * a1 + r1[sx0 + 1] * a2 + r1[sx1 + 1] * a3;
                const uint32_t rSum = r0[sx0 + 2] * a0 + r0[sx1 + 2] * a1 + r1[sx0 + 2] * a2 + r1[sx1 + 2] * a3;
                out[x * 4 + 0] = static_cast<uint8_t>((bSum + aSum / 2) / aSum);
                out[x * 4 + 1] = static_cast<uint8_t>((gSum + aSum / 2) / aSum);
                out[x * 4 + 2] = static_cast<uint8_t>((rSum + aSum / 2) / aSum);
                out[x * 4 + 3] = static_cast<uint8_t>((aSum + 2) >> 2);
            }
        }
    }
    return dst;
}

ImageBuffer toPremultipliedBgra(const ImageBuffer& src) {
    ImageBuffer dst;
    dst.width = src.width;
    dst.height = src.height;
    dst.pixels.resize(src.pixels.size());
    const uint8_t* s = src.pixels.data();
    uint8_t* d = dst.pixels.data();
    const size_t n = src.pixels.size();
    for (size_t i = 0; i < n; i += 4) {
        const uint32_t a = s[i + 3];
        if (a == 255) {
            d[i + 0] = s[i + 0];
            d[i + 1] = s[i + 1];
            d[i + 2] = s[i + 2];
            d[i + 3] = 255;
        } else if (a == 0) {
            d[i + 0] = 0;
            d[i + 1] = 0;
            d[i + 2] = 0;
            d[i + 3] = 0;
        } else {
            d[i + 0] = static_cast<uint8_t>((s[i + 0] * a + 127) / 255);
            d[i + 1] = static_cast<uint8_t>((s[i + 1] * a + 127) / 255);
            d[i + 2] = static_cast<uint8_t>((s[i + 2] * a + 127) / 255);
            d[i + 3] = static_cast<uint8_t>(a);
        }
    }
    return dst;
}

struct BitmapTile {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    ComPtr<ID2D1Bitmap> bmp;
};

// 将任意尺寸 BGRA 图像切片上传为不超过 GPU 最大纹理边长的 D2D 位图瓦片（普通小图仅 1 片，超长图绝不失败）
bool uploadImageTiles(ID2D1RenderTarget* rt, const ImageBuffer& img, std::vector<BitmapTile>& outTiles,
                      bool useAlpha = false) {
    outTiles.clear();
    if (!rt || img.empty()) return false;
    ImageBuffer premulBuf;
    const ImageBuffer* srcPtr = &img;
    if (useAlpha) {
        premulBuf = toPremultipliedBgra(img);
        srcPtr = &premulBuf;
    }
    const ImageBuffer& srcImg = *srcPtr;
    UINT32 gpuMax = rt->GetMaximumBitmapSize();
    int tileMax = static_cast<int>(std::max<UINT32>(64u, std::min<UINT32>(gpuMax, 4096u)));
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          useAlpha ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);

    if (srcImg.width <= tileMax && srcImg.height <= tileMax) {
        BitmapTile t{ 0, 0, srcImg.width, srcImg.height, nullptr };
        if (FAILED(rt->CreateBitmap(D2D1::SizeU(srcImg.width, srcImg.height),
                                    srcImg.pixels.data(), static_cast<UINT32>(srcImg.stride()),
                                    bp, &t.bmp))) {
            return false;
        }
        outTiles.push_back(std::move(t));
        return true;
    }

    std::vector<uint8_t> scratch;
    for (int ty = 0; ty < srcImg.height; ty += tileMax) {
        int th = std::min(tileMax, srcImg.height - ty);
        for (int tx = 0; tx < srcImg.width; tx += tileMax) {
            int tw = std::min(tileMax, srcImg.width - tx);
            const uint8_t* ptr = nullptr;
            UINT32 pitch = 0;
            if (tx == 0 && tw == srcImg.width) {
                ptr = srcImg.pixels.data() + static_cast<size_t>(ty) * srcImg.stride();
                pitch = static_cast<UINT32>(srcImg.stride());
            } else {
                scratch.resize(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4);
                for (int row = 0; row < th; ++row) {
                    std::memcpy(scratch.data() + static_cast<size_t>(row) * tw * 4,
                                srcImg.pixels.data() + (static_cast<size_t>(ty + row) * srcImg.width + tx) * 4,
                                static_cast<size_t>(tw) * 4);
                }
                ptr = scratch.data();
                pitch = static_cast<UINT32>(tw * 4);
            }
            BitmapTile t{ tx, ty, tw, th, nullptr };
            if (FAILED(rt->CreateBitmap(D2D1::SizeU(tw, th), ptr, pitch, bp, &t.bmp))) {
                outTiles.clear();
                return false;
            }
            outTiles.push_back(std::move(t));
        }
    }
    return !outTiles.empty();
}

void drawTiledImage(ID2D1RenderTarget* rt, const std::vector<BitmapTile>& tiles,
                    int srcTotalW, int srcTotalH, D2D1_RECT_F fullDstRect, D2D1_RECT_F clipRect) {
    if (!rt || tiles.empty() || srcTotalW <= 0 || srcTotalH <= 0) return;
    const float sx = (fullDstRect.right - fullDstRect.left) / static_cast<float>(srcTotalW);
    const float sy = (fullDstRect.bottom - fullDstRect.top) / static_cast<float>(srcTotalH);
    const auto oldAA = rt->GetAntialiasMode();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    for (const auto& t : tiles) {
        if (!t.bmp) continue;
        D2D1_RECT_F dst = D2D1::RectF(
            fullDstRect.left + t.x * sx,
            fullDstRect.top + t.y * sy,
            fullDstRect.left + (t.x + t.w) * sx,
            fullDstRect.top + (t.y + t.h) * sy);
        if (dst.right <= clipRect.left || dst.left >= clipRect.right ||
            dst.bottom <= clipRect.top || dst.top >= clipRect.bottom) {
            continue;
        }
        rt->DrawBitmap(t.bmp.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
    rt->SetAntialiasMode(oldAA);
}

// 贴图窗口开启原图覆盖时的旁侧「原图对照」无焦点浮窗（参考 Snow Shot OriginalImagePreviewWindow）
class PinOrigPreview {
public:
    ~PinOrigPreview() { close(); }

    void close() {
        tiles_.clear();
        rt_.Reset();
        if (hwnd_) {
            HWND h = hwnd_;
            hwnd_ = nullptr;
            DestroyWindow(h);
        }
        img_.reset();
    }

    void showFor(HINSTANCE hInst, HWND owner, const ImageBuffer& img, const RECT& pinRect) {
        close();
        if (img.empty() || !gfx().init()) return;
        img_ = img;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
        wc.lpszClassName = kPinOrigClass;
        RegisterClassExW(&wc);

        HMONITOR mon = MonitorFromRect(&pinRect, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        if (mon && GetMonitorInfoW(mon, &mi)) work = mi.rcWork;

        const float dpi = getDpiScaleForWindow(owner);
        const int hdrH = static_cast<int>(std::lround(26.0f * dpi));
        const int pad = static_cast<int>(std::lround(5.0f * dpi));
        const int gap = static_cast<int>(std::lround(8.0f * dpi));
        const int margin = static_cast<int>(std::lround(8.0f * dpi));

        const int rightAvail = (work.right - pinRect.right) - gap - margin - pad * 2;
        const int leftAvail  = (pinRect.left - work.left) - gap - margin - pad * 2;
        const int targetImgW = std::max(24, img_.width);
        const int targetImgH = std::max(24, img_.height);
        const bool useRight = (rightAvail >= targetImgW) || (rightAvail >= leftAvail);
        const int availW = useRight ? rightAvail : leftAvail;
        if (availW < static_cast<int>(std::lround(100.0f * dpi))) {
            img_.reset();
            return;
        }
        const int maxImgH = std::max(60, rectH(work) - hdrH - pad * 2 - margin * 2);
        const float scale = std::min({ 1.0f,
                                       static_cast<float>(availW) / static_cast<float>(targetImgW),
                                       static_cast<float>(maxImgH) / static_cast<float>(targetImgH) });
        const int dispImgW = std::max(40, static_cast<int>(std::lround(targetImgW * scale)));
        const int dispImgH = std::max(24, static_cast<int>(std::lround(targetImgH * scale)));
        const int winW = dispImgW + pad * 2;
        const int winH = dispImgH + hdrH + pad * 2;

        int wx = useRight ? (pinRect.right + gap) : (pinRect.left - gap - winW);
        int wy = pinRect.top - hdrH - pad;
        wx = std::clamp<int>(wx, work.left + margin, std::max<int>(work.left + margin, work.right - margin - winW));
        wy = std::clamp<int>(wy, work.top + margin, std::max<int>(work.top + margin, work.bottom - margin - winH));

        dpi_ = dpi;
        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kPinOrigClass, L"YGShot OrigPreview",
            WS_POPUP,
            wx, wy, winW, winH,
            owner, nullptr, hInst, this);
        if (!hwnd_) {
            img_.reset();
            return;
        }
        ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
    }

private:
    bool ensureRT() {
        if (rt_ && !tiles_.empty()) return true;
        if (!hwnd_ || img_.empty() || !gfx().init()) return false;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        UINT w = static_cast<UINT>(std::max<int>(1, rectW(rc)));
        UINT h = static_cast<UINT>(std::max<int>(1, rectH(rc)));
        D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.0f, 96.0f);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps = D2D1::HwndRenderTargetProperties(
            hwnd_, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_NONE);
        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rtProps, hwndProps, &rt_))) return false;
        rt_->SetDpi(96.0f, 96.0f);
        if (!uploadImageTiles(rt_.Get(), img_, tiles_, imageHasTransparency(img_))) {
            rt_.Reset();
            return false;
        }
        return true;
    }

    void render() {
        if (!ensureRT()) return;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const float w = static_cast<float>(rectW(rc));
        const float h = static_cast<float>(rectH(rc));
        const float hdrH = 26.0f * dpi_;
        const float pad = 5.0f * dpi_;
        const float btnSz = 20.0f * dpi_;
        closeRect_ = D2D1::RectF(w - pad - btnSz, (hdrH - btnSz) * 0.5f + 1.0f * dpi_,
                                 w - pad, (hdrH + btnSz) * 0.5f + 1.0f * dpi_);
        D2D1_RECT_F imgR = D2D1::RectF(pad, hdrH + pad, std::max(pad + 1.0f, w - pad), std::max(hdrH + pad + 1.0f, h - pad));

        rt_->BeginDraw();
        rt_->Clear(D2D1::ColorF(0x0F172A, 1.0f));
        ComPtr<ID2D1SolidColorBrush> bdBr, txtBr, clsBgBr, clsFgBr;
        rt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 1.0f), &bdBr);
        rt_->CreateSolidColorBrush(D2D1::ColorF(0xCBD5E1, 1.0f), &txtBr);
        rt_->CreateSolidColorBrush(closeHover_ ? D2D1::ColorF(0xEF4444, 0.9f) : D2D1::ColorF(0x1E293B, 1.0f), &clsBgBr);
        rt_->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &clsFgBr);
        if (!bdBr || !txtBr || !clsBgBr || !clsFgBr) {
            rt_->EndDraw();
            rt_.Reset();
            tiles_.clear();
            return;
        }

        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     11.5f * dpi_, L"zh-CN", &fmt))) {
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            D2D1_RECT_F titleR = D2D1::RectF(9.0f * dpi_, 2.0f * dpi_, closeRect_.left - 4.0f * dpi_, hdrH);
            const wchar_t* title = tr(StrId::OcrOvOrigTitle);
            rt_->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fmt.Get(), titleR, txtBr.Get());
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            rt_->FillRoundedRectangle(D2D1::RoundedRect(closeRect_, 4.0f * dpi_, 4.0f * dpi_), clsBgBr.Get());
            rt_->DrawTextW(L"✕", 1, fmt.Get(), closeRect_, clsFgBr.Get());
        }
        const float drawSc = std::min((imgR.right - imgR.left) / static_cast<float>(std::max(1, img_.width)),
                                      (imgR.bottom - imgR.top) / static_cast<float>(std::max(1, img_.height)));
        const float dw = img_.width * drawSc;
        const float dh = img_.height * drawSc;
        D2D1_RECT_F fitR = D2D1::RectF(
            imgR.left + ((imgR.right - imgR.left) - dw) * 0.5f,
            imgR.top + ((imgR.bottom - imgR.top) - dh) * 0.5f,
            imgR.left + ((imgR.right - imgR.left) + dw) * 0.5f,
            imgR.top + ((imgR.bottom - imgR.top) + dh) * 0.5f);
        drawTiledImage(rt_.Get(), tiles_, img_.width, img_.height, fitR, imgR);
        rt_->DrawRectangle(imgR, bdBr.Get(), 1.0f);
        rt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), bdBr.Get(), 1.2f);
        if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
            tiles_.clear();
            rt_.Reset();
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        PinOrigPreview* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<PinOrigPreview*>(cs->lpCreateParams);
            if (self) self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<PinOrigPreview*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (self) return self->handleMsg(msg, wp, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT handleMsg(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            render();
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd_, &pt);
                bool inClose = (pt.x >= closeRect_.left && pt.x <= closeRect_.right &&
                                pt.y >= closeRect_.top && pt.y <= closeRect_.bottom);
                SetCursor(LoadCursorW(nullptr, inClose ? IDC_HAND : IDC_SIZEALL));
                return TRUE;
            }
            break;
        case WM_LBUTTONDOWN: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (pt.x >= closeRect_.left && pt.x <= closeRect_.right &&
                pt.y >= closeRect_.top && pt.y <= closeRect_.bottom) {
                ShowWindow(hwnd_, SW_HIDE);
                return 0;
            }
            dragging_ = true;
            GetCursorPos(&dragCursor_);
            GetWindowRect(hwnd_, &dragWin_);
            SetCapture(hwnd_);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (dragging_) {
                POINT cur{};
                GetCursorPos(&cur);
                SetWindowPos(hwnd_, HWND_TOPMOST,
                             dragWin_.left + (cur.x - dragCursor_.x),
                             dragWin_.top + (cur.y - dragCursor_.y),
                             0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                return 0;
            }
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            bool hov = (pt.x >= closeRect_.left && pt.x <= closeRect_.right &&
                        pt.y >= closeRect_.top && pt.y <= closeRect_.bottom);
            if (hov != closeHover_) {
                closeHover_ = hov;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP:
            if (dragging_) { dragging_ = false; ReleaseCapture(); }
            return 0;
        case WM_RBUTTONUP:
            ShowWindow(hwnd_, SW_HIDE);
            return 0;
        case WM_DESTROY:
            tiles_.clear();
            rt_.Reset();
            return 0;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    HWND hwnd_ = nullptr;
    ImageBuffer img_;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    std::vector<BitmapTile> tiles_;
    float dpi_ = 1.0f;
    D2D1_RECT_F closeRect_{};
    bool closeHover_ = false;
    bool dragging_ = false;
    POINT dragCursor_{};
    RECT dragWin_{};
};

struct PinTranslatePayload {
    bool ok = false;
    std::wstring error;
    std::wstring direction;
    std::wstring translatedText;
    std::wstring bilingualText;
    std::wstring translatedTableText;
    size_t lineCount = 0;
    double totalMs = 0.0;
    OcrResult ocr;
    std::vector<std::wstring> translatedParagraphs;
};

enum : UINT {
    IDM_PIN_COPY          = 3001,
    IDM_PIN_SAVE          = 3002,
    IDM_PIN_OCR           = 3006,
    IDM_PIN_TRANSLATE     = 3007,
    IDM_PIN_QR            = 3008,
    IDM_PIN_RESET_SCALE   = 3003,
    IDM_PIN_THUMBNAIL     = 3004,
    IDM_PIN_CLICK_THROUGH = 3005,
    IDM_PIN_CLOSE         = 3009,
};

} // namespace

class PinWindow {
public:
    PinWindow(PinManager* mgr, HINSTANCE hInst, ImageBuffer img,
              std::function<void(const wchar_t*, const wchar_t*)> onNotify)
        : mgr_(mgr), hInst_(hInst), img_(std::move(img)), onNotify_(std::move(onNotify)) {}

    ~PinWindow() {
        origPreview_.close();
        discardRenderTarget();
        if (hwnd_) {
            HWND h = hwnd_;
            hwnd_ = nullptr;
            DestroyWindow(h);
        }
        img_.reset();
    }

    bool create(POINT screenPos) {
        if (img_.empty() || !gfx().init()) return false;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst_;
        wc.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
        wc.lpszClassName = kPinClass;
        RegisterClassExW(&wc);

        // 初始尺寸计算：
        // - 普通图：1:1 显示（若大于当前显示器工作区 85% 则等比缩小）；
        // - 超长竖图 / 超宽横图（整图塞入 85% 后缩放比 < 0.65 且长宽比 >= 2.2）：
        //   默认按短边 1:1 清晰可读比例显示顶部/左侧视口，并自动启用滚动条与等比缩放，避免文字缩成蚂蚁
        RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        HMONITOR mon = MonitorFromPoint(screenPos, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (mon && GetMonitorInfoW(mon, &mi)) work = mi.rcWork;

        const int maxW = std::max(120, static_cast<int>(std::lround(rectW(work) * 0.85f)));
        const int maxH = std::max(120, static_cast<int>(std::lround(rectH(work) * 0.85f)));
        const float fitScale = std::min({ 1.0f,
                                          static_cast<float>(maxW) / static_cast<float>(img_.width),
                                          static_cast<float>(maxH) / static_cast<float>(img_.height) });
        const float aspect = std::max(static_cast<float>(img_.width) / static_cast<float>(std::max(1, img_.height)),
                                      static_cast<float>(img_.height) / static_cast<float>(std::max(1, img_.width)));

        minScale_ = std::min(0.15f, std::max(0.02f, fitScale));
        if (fitScale < 0.65f && aspect >= 2.2f) {
            // 超长/超宽截图：优先保证短边清晰（最高 1:1），窗口限定在屏幕工作区 85% 内通过视口滚览
            float readableScale = (img_.height >= img_.width)
                ? (static_cast<float>(maxW) / static_cast<float>(img_.width))
                : (static_cast<float>(maxH) / static_cast<float>(img_.height));
            scale_ = std::clamp(readableScale, minScale_, 1.0f);
        } else {
            scale_ = fitScale;
        }
        viewX_ = 0.0f;
        viewY_ = 0.0f;

        int w = std::clamp(static_cast<int>(std::lround(img_.width * scale_)), 32, maxW);
        int h = std::clamp(static_cast<int>(std::lround(img_.height * scale_)), 32, maxH);
        screenPos.x = std::clamp<int>(screenPos.x, work.left, std::max<int>(work.left, work.right - w));
        screenPos.y = std::clamp<int>(screenPos.y, work.top, std::max<int>(work.top, work.bottom - h));

        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
            kPinClass, L"YGShot Pin",
            WS_POPUP,
            screenPos.x, screenPos.y, w, h,
            nullptr, nullptr, hInst_, this);
        if (!hwnd_) return false;

        // 含透明像素（多选区/异形合并图）启用每像素透明渲染 (UpdateLayeredWindow + 空白区自动鼠标穿透)
        layeredPerPixel_ = imageHasTransparency(img_);
        if (layeredPerPixel_) {
            render();
            ShowWindow(hwnd_, SW_SHOW);
        } else {
            SetLayeredWindowAttributes(hwnd_, 0, alpha_, LWA_ALPHA);
            ShowWindow(hwnd_, SW_SHOW);
            InvalidateRect(hwnd_, nullptr, FALSE);
            UpdateWindow(hwnd_);
        }
        return true;
    }

    void setVisible(bool visible) {
        if (!visible) origPreview_.close();
        if (hwnd_) ShowWindow(hwnd_, visible ? SW_SHOWNA : SW_HIDE);
    }

    void setClickThrough(bool enable) {
        if (!hwnd_ || clickThrough_ == enable) return;
        clickThrough_ = enable;
        LONG_PTR ex = GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
        if (enable) {
            ex |= WS_EX_TRANSPARENT;
            alphaBeforeClickThrough_ = alpha_;
            if (alpha_ > 170) {
                alpha_ = 165;
            }
            if (onNotify_) onNotify_(kAppName, tr(StrId::PinClickThroughHint));
        } else {
            ex &= ~WS_EX_TRANSPARENT;
            if (alphaBeforeClickThrough_ > 0 && alpha_ == 165) {
                alpha_ = alphaBeforeClickThrough_;
            } else if (alpha_ < 220 && alphaBeforeClickThrough_ == 0) {
                alpha_ = 255;
            }
            alphaBeforeClickThrough_ = 0;
        }
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
        applyWindowAlpha();
        if (!layeredPerPixel_) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    bool isClickThrough() const { return clickThrough_; }

private:
    RECT currentWorkArea() const {
        RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        HMONITOR mon = hwnd_ ? MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST) : nullptr;
        MONITORINFO mi{ sizeof(mi) };
        if (mon && GetMonitorInfoW(mon, &mi)) work = mi.rcWork;
        return work;
    }

    void maxWindowSpan(int& outMaxW, int& outMaxH) const {
        RECT work = currentWorkArea();
        outMaxW = std::clamp(static_cast<int>(std::lround(rectW(work) * 0.92f)), 160, 4096);
        outMaxH = std::clamp(static_cast<int>(std::lround(rectH(work) * 0.92f)), 160, 4096);
    }

    // 严格保证 viewX_ / viewY_ 落在合法范围内（原图坐标系）
    void clampViewport(int winW, int winH) {
        const float visW = static_cast<float>(std::max(1, winW)) / std::max(0.01f, scale_);
        const float visH = static_cast<float>(std::max(1, winH)) / std::max(0.01f, scale_);
        const float maxX = std::max(0.0f, static_cast<float>(img_.width) - visW);
        const float maxY = std::max(0.0f, static_cast<float>(img_.height) - visH);
        viewX_ = std::clamp(viewX_, 0.0f, maxX);
        viewY_ = std::clamp(viewY_, 0.0f, maxY);
    }

    bool hasVScroll(int winH) const {
        return !thumbnail_ && (static_cast<float>(img_.height) * scale_ > static_cast<float>(winH) + 1.0f);
    }
    bool hasHScroll(int winW) const {
        return !thumbnail_ && (static_cast<float>(img_.width) * scale_ > static_cast<float>(winW) + 1.0f);
    }

    // 原图完整区域在当前客户区中的严格等比虚拟矩形（无论窗口是否被屏幕限幅，纵横比永不变形）
    D2D1_RECT_F imageDestRectF(int winW, int winH) const {
        const float contentW = static_cast<float>(img_.width) * scale_;
        const float contentH = static_cast<float>(img_.height) * scale_;
        const float offX = (contentW < static_cast<float>(winW)) ? ((static_cast<float>(winW) - contentW) * 0.5f) : (-viewX_ * scale_);
        const float offY = (contentH < static_cast<float>(winH)) ? ((static_cast<float>(winH) - contentH) * 0.5f) : (-viewY_ * scale_);
        return D2D1::RectF(offX, offY, offX + contentW, offY + contentH);
    }

    // 垂直/水平滚动条轨道与滑块矩形
    void computeScrollbars(int winW, int winH, float dpi,
                           bool& outHasV, D2D1_RECT_F& outVTrack, D2D1_RECT_F& outVThumb,
                           bool& outHasH, D2D1_RECT_F& outHTrack, D2D1_RECT_F& outHThumb) const {
        outHasV = hasVScroll(winH);
        outHasH = hasHScroll(winW);
        const float margin = 4.0f * dpi;
        const float barW = 10.0f * dpi;
        const float minThumb = 28.0f * dpi;
        const float cornerGap = (outHasV && outHasH) ? (barW + margin) : 0.0f;

        if (outHasV) {
            const float trackTop = margin;
            const float trackBot = std::max(trackTop + minThumb, static_cast<float>(winH) - margin - cornerGap);
            const float trackLen = trackBot - trackTop;
            outVTrack = D2D1::RectF(static_cast<float>(winW) - margin - barW, trackTop,
                                    static_cast<float>(winW) - margin, trackBot);
            const float contentH = std::max(1.0f, static_cast<float>(img_.height) * scale_);
            const float thumbLen = std::clamp(trackLen * (static_cast<float>(winH) / contentH), minThumb, trackLen);
            const float maxViewY = std::max(0.001f, static_cast<float>(img_.height) - static_cast<float>(winH) / scale_);
            const float frac = std::clamp(viewY_ / maxViewY, 0.0f, 1.0f);
            const float thumbTop = trackTop + (trackLen - thumbLen) * frac;
            outVThumb = D2D1::RectF(outVTrack.left, thumbTop, outVTrack.right, thumbTop + thumbLen);
        }
        if (outHasH) {
            const float trackLeft = margin;
            const float trackRight = std::max(trackLeft + minThumb, static_cast<float>(winW) - margin - cornerGap);
            const float trackLen = trackRight - trackLeft;
            outHTrack = D2D1::RectF(trackLeft, static_cast<float>(winH) - margin - barW,
                                    trackRight, static_cast<float>(winH) - margin);
            const float contentW = std::max(1.0f, static_cast<float>(img_.width) * scale_);
            const float thumbLen = std::clamp(trackLen * (static_cast<float>(winW) / contentW), minThumb, trackLen);
            const float maxViewX = std::max(0.001f, static_cast<float>(img_.width) - static_cast<float>(winW) / scale_);
            const float frac = std::clamp(viewX_ / maxViewX, 0.0f, 1.0f);
            const float thumbLeft = trackLeft + (trackLen - thumbLen) * frac;
            outHThumb = D2D1::RectF(thumbLeft, outHTrack.top, thumbLeft + thumbLen, outHTrack.bottom);
        }
    }

    void ensureMipsBuilt() {
        if (mipsBuilt_ || img_.empty()) return;
        mipsBuilt_ = true;
        if (std::max(img_.width, img_.height) <= 512) return;
        const ImageBuffer* cur = &img_;
        for (int lv = 0; lv < 3; ++lv) {
            if (cur->width < 64 && cur->height < 64) break;
            ImageBuffer next = downsample2xBox(*cur);
            if (next.empty()) break;
            mipImgs_.push_back(std::move(next));
            cur = &mipImgs_.back();
        }
    }

    void requestRepaint() {
        if (!hwnd_) return;
        if (layeredPerPixel_) {
            render();
        } else {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void applyWindowAlpha() {
        if (!hwnd_) return;
        if (layeredPerPixel_) {
            render();
        } else {
            SetLayeredWindowAttributes(hwnd_, 0, alpha_, LWA_ALPHA);
        }
    }

    void releaseLayerSurface() {
        if (layerDc_) {
            if (layerOldBmp_) {
                SelectObject(layerDc_, layerOldBmp_);
                layerOldBmp_ = nullptr;
            }
            DeleteDC(layerDc_);
            layerDc_ = nullptr;
        }
        if (layerBmp_) {
            DeleteObject(layerBmp_);
            layerBmp_ = nullptr;
        }
        layerBits_ = nullptr;
        layerW_ = 0;
        layerH_ = 0;
    }

    bool ensureLayerSurface(int w, int h) {
        if (w <= 0 || h <= 0) return false;
        if (layerDc_ && layerBmp_ && layerBits_ && layerW_ == w && layerH_ == h) return true;
        releaseLayerSurface();
        HDC screenDc = GetDC(nullptr);
        layerDc_ = CreateCompatibleDC(screenDc);
        if (screenDc) ReleaseDC(nullptr, screenDc);
        if (!layerDc_) return false;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h; // Top-Down 32bpp 预乘 BGRA DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        layerBmp_ = CreateDIBSection(layerDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!layerBmp_ || !bits) {
            releaseLayerSurface();
            return false;
        }
        layerOldBmp_ = SelectObject(layerDc_, layerBmp_);
        layerBits_ = static_cast<uint8_t*>(bits);
        layerW_ = w;
        layerH_ = h;
        return true;
    }

    bool ensureRenderTarget() {
        if (!hwnd_ || img_.empty() || !gfx().init()) return false;
        if (layeredPerPixel_) {
            if (dcRt_ && !baseTiles_.empty()) return true;
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            if (FAILED(gfx().d2d->CreateDCRenderTarget(&props, &dcRt_)) || !dcRt_) return false;
            dcRt_->SetDpi(96.0f, 96.0f);
            if (!uploadImageTiles(dcRt_.Get(), img_, baseTiles_, true)) {
                dcRt_.Reset();
                return false;
            }
            mipTiles_.clear();
            return true;
        }
        if (rt_ && !baseTiles_.empty()) return true;

        RECT rc{};
        GetClientRect(hwnd_, &rc);
        UINT w = static_cast<UINT>(std::max<int>(1, rectW(rc)));
        UINT h = static_cast<UINT>(std::max<int>(1, rectH(rc)));

        D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.0f, 96.0f);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps = D2D1::HwndRenderTargetProperties(
            hwnd_, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_NONE);

        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rtProps, hwndProps, &rt_))) return false;
        rt_->SetDpi(96.0f, 96.0f);

        if (!uploadImageTiles(rt_.Get(), img_, baseTiles_, false)) {
            rt_.Reset();
            return false;
        }
        mipTiles_.clear();
        return true;
    }

    void discardRenderTarget() {
        baseTiles_.clear();
        mipTiles_.clear();
        rt_.Reset();
        dcRt_.Reset();
        releaseLayerSurface();
    }

    void render() {
        if (!ensureRenderTarget()) return;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const int winW = std::max<int>(1, rectW(rc));
        const int winH = std::max<int>(1, rectH(rc));
        const float w = static_cast<float>(winW);
        const float h = static_cast<float>(winH);
        const float dpi = getDpiScaleForWindow(hwnd_);

        ID2D1RenderTarget* activeRt = nullptr;
        if (layeredPerPixel_) {
            if (!ensureLayerSurface(winW, winH)) return;
            RECT bindRc{ 0, 0, winW, winH };
            if (FAILED(dcRt_->BindDC(layerDc_, &bindRc))) return;
            activeRt = dcRt_.Get();
        } else {
            activeRt = rt_.Get();
        }

        activeRt->BeginDraw();
        if (layeredPerPixel_) {
            activeRt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
        } else {
            activeRt->Clear(D2D1::ColorF(0x0F172A, 1.0f));
        }

        auto releaseMipsIfAny = [&]() {
            if (!mipTiles_.empty() || !mipImgs_.empty()) {
                mipTiles_.clear();
                mipTiles_.shrink_to_fit();
                mipImgs_.clear();
                mipImgs_.shrink_to_fit();
                mipsBuilt_ = false;
            }
        };

        if (thumbnail_) {
            if (layeredPerPixel_) {
                ComPtr<ID2D1SolidColorBrush> cardBg;
                if (SUCCEEDED(activeRt->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.84f), &cardBg))) {
                    activeRt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(1.0f, 1.0f, w - 1.0f, h - 1.0f), 6.0f * dpi, 6.0f * dpi), cardBg.Get());
                }
            }
            // 缩略图模式：按严格等比 Cover 裁剪展示顶部居中区域，不再把超长图压成细线
            const float sc = layeredPerPixel_
                ? std::min(w / static_cast<float>(img_.width), h / static_cast<float>(img_.height))
                : std::max(w / static_cast<float>(img_.width), h / static_cast<float>(img_.height));
            const float cw = img_.width * sc;
            const float ch = img_.height * sc;
            D2D1_RECT_F fullDst = layeredPerPixel_
                ? D2D1::RectF((w - cw) * 0.5f, (h - ch) * 0.5f, (w + cw) * 0.5f, (h + ch) * 0.5f)
                : D2D1::RectF((w - cw) * 0.5f, 0.0f, (w + cw) * 0.5f, ch);
            int mipIdx = -1;
            if (sc < 0.65f) {
                ensureMipsBuilt();
                if (sc < 0.16f && mipImgs_.size() >= 3) mipIdx = 2;
                else if (sc < 0.32f && mipImgs_.size() >= 2) mipIdx = 1;
                else if (mipImgs_.size() >= 1) mipIdx = 0;
                if (mipIdx >= 0) {
                    if (mipTiles_.size() <= static_cast<size_t>(mipIdx)) mipTiles_.resize(static_cast<size_t>(mipIdx) + 1);
                    if (mipTiles_[static_cast<size_t>(mipIdx)].empty()) {
                        uploadImageTiles(activeRt, mipImgs_[static_cast<size_t>(mipIdx)], mipTiles_[static_cast<size_t>(mipIdx)], layeredPerPixel_);
                    }
                }
            } else if (sc >= 0.85f) {
                releaseMipsIfAny();
            }
            if (mipIdx >= 0 && !mipTiles_[static_cast<size_t>(mipIdx)].empty()) {
                const auto& mi = mipImgs_[static_cast<size_t>(mipIdx)];
                drawTiledImage(activeRt, mipTiles_[static_cast<size_t>(mipIdx)], mi.width, mi.height,
                               fullDst, D2D1::RectF(0, 0, w, h));
            } else {
                drawTiledImage(activeRt, baseTiles_, img_.width, img_.height, fullDst, D2D1::RectF(0, 0, w, h));
            }
        } else {
            clampViewport(winW, winH);
            const D2D1_RECT_F imgDst = imageDestRectF(winW, winH);

            // 低倍率全览时优先使用盒式平均 Mip 金字塔消除文字锯齿，>= 65% 直接使用原图瓦片锐利绘制
            int mipIdx = -1;
            if (scale_ < 0.65f) {
                ensureMipsBuilt();
                if (scale_ < 0.16f && mipImgs_.size() >= 3) mipIdx = 2;
                else if (scale_ < 0.32f && mipImgs_.size() >= 2) mipIdx = 1;
                else if (mipImgs_.size() >= 1) mipIdx = 0;
                if (mipIdx >= 0) {
                    if (mipTiles_.size() <= static_cast<size_t>(mipIdx)) mipTiles_.resize(static_cast<size_t>(mipIdx) + 1);
                    if (mipTiles_[static_cast<size_t>(mipIdx)].empty()) {
                        uploadImageTiles(activeRt, mipImgs_[static_cast<size_t>(mipIdx)], mipTiles_[static_cast<size_t>(mipIdx)], layeredPerPixel_);
                    }
                }
            } else if (scale_ >= 0.85f) {
                // 滞回释放（<65% 构建，>=85% 回收）：避免临界点抖动，同时归还 Mip 显存与 CPU 金字塔内存
                releaseMipsIfAny();
            }

            if (mipIdx >= 0 && !mipTiles_[static_cast<size_t>(mipIdx)].empty()) {
                const auto& mi = mipImgs_[static_cast<size_t>(mipIdx)];
                drawTiledImage(activeRt, mipTiles_[static_cast<size_t>(mipIdx)], mi.width, mi.height,
                               imgDst, D2D1::RectF(0, 0, w, h));
            } else {
                drawTiledImage(activeRt, baseTiles_, img_.width, img_.height, imgDst, D2D1::RectF(0, 0, w, h));
            }

            // 原图沉浸式 OCR / 翻译覆盖层（严格对齐当前等比视口坐标，复制/保存贴图仍输出干净原图）
            if (ocrOverlay_.active()) {
                activeRt->PushAxisAlignedClip(D2D1::RectF(0, 0, w, h), D2D1_ANTIALIAS_MODE_ALIASED);
                ocrOverlay_.render(activeRt, imgDst, dpi);
                activeRt->PopAxisAlignedClip();
            }

            // 内容超出窗口时绘制精致半透明圆角滚动条（支持直接拖动快速翻阅长图）
            bool hasV = false, hasH = false;
            D2D1_RECT_F vTrack{}, vThumb{}, hTrack{}, hThumb{};
            computeScrollbars(winW, winH, dpi, hasV, vTrack, vThumb, hasH, hTrack, hThumb);
            if (hasV || hasH) {
                ComPtr<ID2D1SolidColorBrush> trBr, thBr, thHotBr;
                activeRt->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.26f), &trBr);
                activeRt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.72f), &thBr);
                activeRt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.96f), &thHotBr);
                auto drawBar = [&](const D2D1_RECT_F& track, const D2D1_RECT_F& thumb, bool vertical, bool hot) {
                    const float inset = hot ? (1.0f * dpi) : (2.2f * dpi);
                    D2D1_RECT_F tr = vertical
                        ? D2D1::RectF(track.left + inset, track.top, track.right - inset, track.bottom)
                        : D2D1::RectF(track.left, track.top + inset, track.right, track.bottom - inset);
                    D2D1_RECT_F th = vertical
                        ? D2D1::RectF(thumb.left + inset, thumb.top, thumb.right - inset, thumb.bottom)
                        : D2D1::RectF(thumb.left, thumb.top + inset, thumb.right, thumb.bottom - inset);
                    float rr = std::max(2.0f, (vertical ? (tr.right - tr.left) : (tr.bottom - tr.top)) * 0.5f);
                    if (trBr) activeRt->FillRoundedRectangle(D2D1::RoundedRect(tr, rr, rr), trBr.Get());
                    if (hot ? thHotBr : thBr) {
                        activeRt->FillRoundedRectangle(D2D1::RoundedRect(th, rr, rr), (hot ? thHotBr : thBr).Get());
                    }
                };
                if (hasV) drawBar(vTrack, vThumb, true, hoverVScroll_ || draggingVScroll_);
                if (hasH) drawBar(hTrack, hThumb, false, hoverHScroll_ || draggingHScroll_);
            }

            // 滚轮缩放时短暂浮现比例胶囊（如 100%），1 秒后自动隐去
            if (showZoomHud_) {
                wchar_t zbuf[32]{};
                swprintf_s(zbuf, L"%d%%", static_cast<int>(std::lround(scale_ * 100.0f)));
                const float hudW = 54.0f * dpi;
                const float hudH = 24.0f * dpi;
                const float pad = 10.0f * dpi;
                if (w >= hudW + pad * 2.0f && h >= hudH + pad * 2.0f) {
                    D2D1_RECT_F hr = D2D1::RectF(w - pad - (hasV ? 14.0f * dpi : 0.0f) - hudW,
                                                 pad,
                                                 w - pad - (hasV ? 14.0f * dpi : 0.0f),
                                                 pad + hudH);
                    ComPtr<ID2D1SolidColorBrush> bgBr, fgBr;
                    activeRt->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.80f), &bgBr);
                    activeRt->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &fgBr);
                    if (bgBr) activeRt->FillRoundedRectangle(D2D1::RoundedRect(hr, 6.0f * dpi, 6.0f * dpi), bgBr.Get());
                    ComPtr<IDWriteTextFormat> zfmt;
                    if (fgBr && SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                                         12.0f * dpi, L"en-US", &zfmt))) {
                        zfmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        zfmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        activeRt->DrawTextW(zbuf, static_cast<UINT32>(wcslen(zbuf)), zfmt.Get(), hr, fgBr.Get());
                    }
                }
            }
        }

        // 精细实线边框区分焦点/穿透/普通状态
        ComPtr<ID2D1SolidColorBrush> borderBr;
        uint32_t borderCol = clickThrough_ ? 0xF59E0B : (focused_ ? 0x38BDF8 : 0x64748B);
        if (!layeredPerPixel_ || thumbnail_) {
            if (SUCCEEDED(activeRt->CreateSolidColorBrush(colorFromRGB(borderCol, 0.9f), &borderBr))) {
                activeRt->DrawRectangle(D2D1::RectF(1.0f, 1.0f, w - 1.0f, h - 1.0f), borderBr.Get(), 2.0f);
            }
        }
        HRESULT endHr = activeRt->EndDraw();
        if (endHr == D2DERR_RECREATE_TARGET) {
            discardRenderTarget();
            if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (layeredPerPixel_) {
            // 透明异形贴图：沿有效像素的实际异形外轮廓绘制清晰的 2px 实线蓝框（焦点蓝/失焦灰/穿透橙），
            // 既与背景清晰区分、与普通钉图视觉一致，又保持空白处绝对真透明与鼠标穿透
            if (!thumbnail_ && layerBits_ && !img_.empty()) {
                const D2D1_RECT_F imgDst = imageDestRectF(winW, winH);
                const float invScaleX = (imgDst.right > imgDst.left)
                    ? (static_cast<float>(img_.width) / (imgDst.right - imgDst.left)) : 0.0f;
                const float invScaleY = (imgDst.bottom > imgDst.top)
                    ? (static_cast<float>(img_.height) / (imgDst.bottom - imgDst.top)) : 0.0f;
                if (invScaleX > 0.0f && invScaleY > 0.0f) {
                    std::vector<uint8_t> solid(static_cast<size_t>(winW) * static_cast<size_t>(winH), 0);
                    for (int y = 0; y < winH; ++y) {
                        const float fy = (static_cast<float>(y) + 0.5f - imgDst.top) * invScaleY;
                        const int iy = static_cast<int>(std::floor(fy));
                        if (iy < 0 || iy >= img_.height) continue;
                        const uint8_t* srcRow = img_.pixels.data() + static_cast<size_t>(iy) * img_.width * 4;
                        uint8_t* sRow = solid.data() + static_cast<size_t>(y) * winW;
                        for (int x = 0; x < winW; ++x) {
                            const float fx = (static_cast<float>(x) + 0.5f - imgDst.left) * invScaleX;
                            const int ix = static_cast<int>(std::floor(fx));
                            if (ix >= 0 && ix < img_.width && srcRow[ix * 4 + 3] > 127) {
                                sRow[x] = 1;
                            }
                        }
                    }

                    bool hasV = false, hasH = false;
                    D2D1_RECT_F vTrack{}, vThumb{}, hTrack{}, hThumb{};
                    computeScrollbars(winW, winH, dpi, hasV, vTrack, vThumb, hasH, hTrack, hThumb);
                    D2D1_RECT_F hudRc{};
                    if (showZoomHud_) {
                        const float hudW = 54.0f * dpi, hudH = 24.0f * dpi, pad = 10.0f * dpi;
                        if (w >= hudW + pad * 2.0f && h >= hudH + pad * 2.0f) {
                            hudRc = D2D1::RectF(w - pad - (hasV ? 14.0f * dpi : 0.0f) - hudW, pad,
                                                w - pad - (hasV ? 14.0f * dpi : 0.0f), pad + hudH);
                        }
                    }
                    auto inUi = [](int x, int y, const D2D1_RECT_F& r) {
                        return r.right > r.left && x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
                    };

                    const uint8_t brB = static_cast<uint8_t>(borderCol & 0xFF);
                    const uint8_t brG = static_cast<uint8_t>((borderCol >> 8) & 0xFF);
                    const uint8_t brR = static_cast<uint8_t>((borderCol >> 16) & 0xFF);

                    auto isSolidAt = [&](int x, int y) -> bool {
                        if (x < 0 || x >= winW || y < 0 || y >= winH) return false;
                        return solid[static_cast<size_t>(y) * winW + x] != 0;
                    };

                    for (int y = 0; y < winH; ++y) {
                        uint8_t* dstRow = layerBits_ + static_cast<size_t>(y) * winW * 4;
                        const uint8_t* sRow = solid.data() + static_cast<size_t>(y) * winW;
                        for (int x = 0; x < winW; ++x) {
                            if (!sRow[x]) continue;
                            // 距异形有效区外边界 <= 2px（含窗口边缘）即绘制清晰 2px 实线蓝框
                            bool onEdge =
                                !isSolidAt(x - 1, y) || !isSolidAt(x + 1, y) ||
                                !isSolidAt(x, y - 1) || !isSolidAt(x, y + 1) ||
                                !isSolidAt(x - 2, y) || !isSolidAt(x + 2, y) ||
                                !isSolidAt(x, y - 2) || !isSolidAt(x, y + 2) ||
                                !isSolidAt(x - 1, y - 1) || !isSolidAt(x + 1, y - 1) ||
                                !isSolidAt(x - 1, y + 1) || !isSolidAt(x + 1, y + 1);
                            if (!onEdge) continue;
                            if ((hasV && inUi(x, y, vTrack)) || (hasH && inUi(x, y, hTrack)) || inUi(x, y, hudRc)) {
                                continue;
                            }
                            dstRow[x * 4 + 0] = brB;
                            dstRow[x * 4 + 1] = brG;
                            dstRow[x * 4 + 2] = brR;
                            dstRow[x * 4 + 3] = 255;
                        }
                    }
                }
            }
            RECT wr{};
            GetWindowRect(hwnd_, &wr);
            POINT ptDst{ wr.left, wr.top };
            SIZE sz{ winW, winH };
            POINT ptSrc{ 0, 0 };
            BLENDFUNCTION bf{};
            bf.BlendOp = AC_SRC_OVER;
            bf.SourceConstantAlpha = alpha_;
            bf.AlphaFormat = AC_SRC_ALPHA;
            UpdateLayeredWindow(hwnd_, nullptr, &ptDst, &sz, layerDc_, &ptSrc, 0, &bf, ULW_ALPHA);
        }
    }

    // 严格等比应用新缩放倍率：窗口不超过当前显示器工作区 92%，超出部分自动转为清晰视口滚动，绝不压扁变形
    void applyScale(float nextScale, const POINT* anchorClientPt, bool showHud) {
        int maxW = 0, maxH = 0;
        maxWindowSpan(maxW, maxH);
        const float fitScale = std::min({ 1.0f,
                                          static_cast<float>(maxW) / static_cast<float>(std::max(1, img_.width)),
                                          static_cast<float>(maxH) / static_cast<float>(std::max(1, img_.height)) });
        minScale_ = std::min(0.15f, std::max(0.02f, fitScale));
        nextScale = std::clamp(nextScale, minScale_, 5.0f);

        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        const int oldW = std::max<int>(1, rectW(wr));
        const int oldH = std::max<int>(1, rectH(wr));

        // 缩放前先计算锚点对应的原图像素坐标
        const float axCli = anchorClientPt ? static_cast<float>(anchorClientPt->x) : (oldW * 0.5f);
        const float ayCli = anchorClientPt ? static_cast<float>(anchorClientPt->y) : (oldH * 0.5f);
        const D2D1_RECT_F oldDst = imageDestRectF(oldW, oldH);
        const float anchorImgX = std::clamp((axCli - oldDst.left) / std::max(0.01f, scale_), 0.0f, static_cast<float>(img_.width));
        const float anchorImgY = std::clamp((ayCli - oldDst.top) / std::max(0.01f, scale_), 0.0f, static_cast<float>(img_.height));

        const int contentW = std::max(1, static_cast<int>(std::lround(img_.width * nextScale)));
        const int contentH = std::max(1, static_cast<int>(std::lround(img_.height * nextScale)));
        const int newW = std::clamp(contentW, 24, maxW);
        const int newH = std::clamp(contentH, 24, maxH);

        scale_ = nextScale;

        int nx = wr.left;
        int ny = wr.top;
        if (anchorClientPt) {
            // 让锚点处的图像内容在屏幕上尽量保持原位不漂移
            const float desiredCursorScrX = static_cast<float>(wr.left) + axCli;
            const float desiredCursorScrY = static_cast<float>(wr.top) + ayCli;
            if (newW >= contentW) {
                const float padX = (newW > contentW) ? ((newW - contentW) * 0.5f) : 0.0f;
                nx = static_cast<int>(std::lround(desiredCursorScrX - (padX + anchorImgX * scale_)));
                viewX_ = 0.0f;
            } else {
                nx = wr.left + (oldW - newW) / 2;
                RECT work = currentWorkArea();
                nx = std::clamp<int>(nx, work.left, std::max<int>(work.left, work.right - newW));
                const float newCliX = desiredCursorScrX - static_cast<float>(nx);
                viewX_ = anchorImgX - newCliX / scale_;
            }
            if (newH >= contentH) {
                const float padY = (newH > contentH) ? ((newH - contentH) * 0.5f) : 0.0f;
                ny = static_cast<int>(std::lround(desiredCursorScrY - (padY + anchorImgY * scale_)));
                viewY_ = 0.0f;
            } else {
                ny = wr.top + (oldH - newH) / 2;
                RECT work = currentWorkArea();
                ny = std::clamp<int>(ny, work.top, std::max<int>(work.top, work.bottom - newH));
                const float newCliY = desiredCursorScrY - static_cast<float>(ny);
                viewY_ = anchorImgY - newCliY / scale_;
            }
        } else {
            nx += (oldW - newW) / 2;
            ny += (oldH - newH) / 2;
            RECT work = currentWorkArea();
            nx = std::clamp<int>(nx, work.left, std::max<int>(work.left, work.right - newW));
            ny = std::clamp<int>(ny, work.top, std::max<int>(work.top, work.bottom - newH));
        }

        // 防止缩放时窗口完全飘出屏幕可见区域
        RECT work = currentWorkArea();
        const int keepVis = 48;
        nx = std::clamp<int>(nx, work.left - newW + keepVis, work.right - keepVis);
        ny = std::clamp<int>(ny, work.top - newH + keepVis, work.bottom - keepVis);

        clampViewport(newW, newH);
        SetWindowPos(hwnd_, HWND_TOPMOST, nx, ny, newW, newH, SWP_NOACTIVATE);
        if (rt_) rt_->Resize(D2D1::SizeU(static_cast<UINT32>(newW), static_cast<UINT32>(newH)));
        if (showHud) {
            showZoomHud_ = true;
            SetTimer(hwnd_, kTimerZoomHud, 900, nullptr);
        }
        requestRepaint();
    }

    void applySize(int newW, int newH, bool keepCenter = true) {
        int maxW = 0, maxH = 0;
        maxWindowSpan(maxW, maxH);
        newW = std::clamp(newW, 24, maxW);
        newH = std::clamp(newH, 24, maxH);
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        int nx = wr.left;
        int ny = wr.top;
        if (keepCenter) {
            nx += (rectW(wr) - newW) / 2;
            ny += (rectH(wr) - newH) / 2;
        }
        SetWindowPos(hwnd_, HWND_TOPMOST, nx, ny, newW, newH, SWP_NOACTIVATE);
        if (rt_) rt_->Resize(D2D1::SizeU(static_cast<UINT32>(newW), static_cast<UINT32>(newH)));
        requestRepaint();
    }

    void toggleThumbnail() {
        thumbnail_ = !thumbnail_;
        if (thumbnail_) {
            origPreview_.close();
            showZoomHud_ = false;
            KillTimer(hwnd_, kTimerZoomHud);
            applySize(80, 80, false);
        } else {
            applyScale(scale_, nullptr, false);
        }
    }

    void showMenu() {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, IDM_PIN_COPY,          tr(StrId::PinMenuCopy));
        AppendMenuW(menu, MF_STRING, IDM_PIN_SAVE,          tr(StrId::PinMenuSave));
        AppendMenuW(menu, MF_STRING, IDM_PIN_OCR,           tr(StrId::PinMenuOcr));
        const AppSettings curTransSettings = getActiveAppSettings();
        std::wstring transMenuLbl;
        if (curTransSettings.translateProvider == TranslateOffline) {
            transMenuLbl = tr(StrId::PinMenuTranslate);
        } else {
            const StrId provNameId = (curTransSettings.translateProvider == TranslateBilibili) ? StrId::TransProvBilibili
                                   : (curTransSettings.translateProvider == TranslateDoubao)   ? StrId::TransProvDoubao
                                                                                               : StrId::TransProvCustom;
            wchar_t mbuf[128]{};
            swprintf_s(mbuf, tr(StrId::PinMenuTranslateOnlineFmt), tr(provNameId));
            transMenuLbl = mbuf;
        }
        AppendMenuW(menu, MF_STRING, IDM_PIN_TRANSLATE,     transMenuLbl.c_str());
        AppendMenuW(menu, MF_STRING, IDM_PIN_QR,            tr(StrId::PinMenuQr));
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_PIN_RESET_SCALE,   tr(StrId::PinMenuResetScale));
        AppendMenuW(menu, MF_STRING, IDM_PIN_THUMBNAIL,     thumbnail_ ? tr(StrId::PinMenuExpand) : tr(StrId::PinMenuCollapse));
        AppendMenuW(menu, MF_STRING, IDM_PIN_CLICK_THROUGH, tr(StrId::PinMenuClickThrough));
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_PIN_CLOSE,         tr(StrId::PinMenuClose));

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd_);
        UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
        DestroyMenu(menu);

        switch (cmd) {
        case IDM_PIN_COPY:
            if (!copyImageToClipboard(hwnd_, img_) && onNotify_) {
                onNotify_(kAppName, L"复制到剪贴板失败，可能被其他程序占用");
            }
            break;
        case IDM_PIN_SAVE: {
            std::wstring p;
            if (saveImageWithDialog(hwnd_, img_, &p) && onNotify_) {
                wchar_t nbuf[512]{};
                swprintf_s(nbuf, tr(StrId::ToastSavedFmt), p.c_str());
                onNotify_(kAppName, nbuf);
            }
            break;
        }
        case IDM_PIN_OCR: {
            ocrUseOverlay_ = getActiveAppSettings().ocrOverlayMode;
            if (!ocrUseOverlay_) {
                ocrOverlay_.clear();
                ocrOverlayDragging_ = false;
                origPreview_.close();
            }
            ImageBuffer imgCopy = flattenAlphaOnWhite(img_);
            HWND target = hwnd_;
            float dpi = getDpiScaleForWindow(hwnd_);
            std::thread([img = std::move(imgCopy), dpi, target]() mutable {
                auto* res = new OcrResult(OcrClient::instance().recognize(img, dpi));
                if (!PostMessageW(target, WM_PIN_OCR_DONE, 0, reinterpret_cast<LPARAM>(res))) {
                    delete res;
                }
            }).detach();
            break;
        }
        case IDM_PIN_TRANSLATE: {
            const AppSettings transCfg = getActiveAppSettings();
            const bool isOnlineTrans = (transCfg.translateProvider != TranslateOffline);
            std::wstring transErr;
            if (!validateTranslateReady(transCfg, transErr)) {
                RECT wr{};
                GetWindowRect(hwnd_, &wr);
                showTranslateResultPanel(hInst_, hwnd_, L"en-zh", transErr, L"", 0, 0.0, wr, true, nullptr);
                if (onNotify_) onNotify_(kAppName, isOnlineTrans ? transErr.c_str() : tr(StrId::ErrTransMissing));
                break;
            }
            transUseOverlay_ = transCfg.ocrOverlayMode;
            if (!transUseOverlay_) {
                ocrOverlay_.clear();
                ocrOverlayDragging_ = false;
                origPreview_.close();
            }
            ImageBuffer imgCopy = flattenAlphaOnWhite(img_);
            HWND target = hwnd_;
            float dpi = getDpiScaleForWindow(hwnd_);
            const wchar_t* errOcrFail    = tr(StrId::ErrOcrFail);
            const wchar_t* errNoTransTxt = tr(StrId::ErrNoTransText);
            const wchar_t* errTransFail  = isOnlineTrans ? tr(StrId::ErrTransOnlineFail) : tr(StrId::ErrTransFail);
            std::thread([img = std::move(imgCopy), dpi, target, errOcrFail, errNoTransTxt, errTransFail]() mutable {
                auto* out = new PinTranslatePayload();
                OcrResult ocr = OcrClient::instance().recognize(img, dpi);
                if (!ocr.ok) {
                    out->error = ocr.error.empty() ? errOcrFail : ocr.error;
                } else if (ocr.plainText.empty()) {
                    out->error = errNoTransTxt;
                } else {
                    std::vector<std::wstring> srcLines = OcrOverlayLayer::buildParagraphTexts(ocr);
                    if (srcLines.empty()) {
                        size_t pos = 0;
                        while (pos <= ocr.plainText.size()) {
                            size_t nl = ocr.plainText.find(L'\n', pos);
                            std::wstring line = (nl == std::wstring::npos)
                                ? ocr.plainText.substr(pos)
                                : ocr.plainText.substr(pos, nl - pos);
                            if (!line.empty() && line.back() == L'\r') line.pop_back();
                            if (!line.empty()) srcLines.push_back(std::move(line));
                            if (nl == std::wstring::npos) break;
                            pos = nl + 1;
                        }
                    }
                    std::vector<std::wstring> batchInputs = srcLines;
                    std::vector<std::wstring> tableCells;
                    const size_t paraCount = srcLines.size();
                    if (ocr.isTable && !ocr.tableText.empty()) {
                        tableCells = extractTsvNonEmptyCells(ocr.tableText);
                        batchInputs.insert(batchInputs.end(), tableCells.begin(), tableCells.end());
                    }
                    TranslateBatchResult tr = TranslateClient::instance().translateLines(batchInputs);
                    if (!tr.ok) {
                        out->error = tr.error.empty() ? errTransFail : tr.error;
                    } else {
                        out->ok = true;
                        out->direction = tr.direction;
                        out->lineCount = std::min(paraCount, tr.lines.size());
                        out->totalMs = ocr.msFind + ocr.msRead + tr.elapsedMs;
                        out->ocr = std::move(ocr);
                        out->translatedParagraphs.assign(tr.lines.begin(),
                                                         tr.lines.begin() + static_cast<ptrdiff_t>(out->lineCount));
                        for (size_t i = 0; i < out->lineCount; ++i) {
                            if (i > 0) {
                                out->translatedText += L"\r\n";
                                out->bilingualText += L"\r\n\r\n";
                            }
                            out->translatedText += tr.lines[i];
                            out->bilingualText += srcLines[i] + L"\r\n→ " + tr.lines[i];
                        }
                        if (!tableCells.empty() && tr.lines.size() >= paraCount + tableCells.size()) {
                            std::vector<std::wstring> trCells(
                                tr.lines.begin() + static_cast<ptrdiff_t>(paraCount),
                                tr.lines.begin() + static_cast<ptrdiff_t>(paraCount + tableCells.size()));
                            out->translatedTableText = rebuildTsvWithTranslatedCells(out->ocr.tableText, trCells);
                        }
                    }
                }
                if (!PostMessageW(target, WM_PIN_TRANSLATE_DONE, 0, reinterpret_cast<LPARAM>(out))) {
                    delete out;
                }
            }).detach();
            break;
        }
        case IDM_PIN_QR: {
            QrScanResult qr = scanQrCodes(img_);
            presentQrScanResult(hwnd_, qr, onNotify_);
            break;
        }
        case IDM_PIN_RESET_SCALE:
            thumbnail_ = false;
            viewX_ = 0.0f;
            viewY_ = 0.0f;
            applyScale(1.0f, nullptr, true);
            break;
        case IDM_PIN_THUMBNAIL:
            toggleThumbnail();
            break;
        case IDM_PIN_CLICK_THROUGH:
            setClickThrough(true);
            break;
        case IDM_PIN_CLOSE:
            mgr_->removePin(this);
            break;
        }
    }

    D2D1_RECT_F clientRectF() const {
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        return imageDestRectF(std::max<int>(1, rectW(rc)), std::max<int>(1, rectH(rc)));
    }

    void handleOcrOverlayAction(OcrOverlayLayer::Action act) {
        if (act == OcrOverlayLayer::Action::CopiedText) {
            if (onNotify_) {
                onNotify_(kAppName, ocrOverlay_.isTranslateMode() ? tr(StrId::ToastTransCopied) : tr(StrId::ToastOcrCopied));
            }
        } else if (act == OcrOverlayLayer::Action::SwitchToPanel) {
            const bool wasTrans = ocrOverlay_.isTranslateMode();
            OcrResult cachedOcr = ocrOverlay_.lastOcrResult();
            ocrOverlay_.clear();
            ocrOverlayDragging_ = false;
            origPreview_.close();
            RECT wr{};
            GetWindowRect(hwnd_, &wr);
            if (wasTrans) {
                showTranslateResultPanel(hInst_, hwnd_,
                                         lastTransDir_.empty() ? L"en-zh" : lastTransDir_,
                                         lastTransText_, lastTransBilingual_,
                                         lastTransLineCount_, lastTransMs_,
                                         wr, true, nullptr, lastTransTable_);
            } else {
                showOcrResultPanel(hInst_, hwnd_, cachedOcr, wr, true, nullptr);
            }
            requestRepaint();
        } else if (act == OcrOverlayLayer::Action::Closed) {
            ocrOverlayDragging_ = false;
            origPreview_.close();
            requestRepaint();
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        PinWindow* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<PinWindow*>(cs->lpCreateParams);
            if (self) self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<PinWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (msg == WM_NCDESTROY) {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        }
        if (self) return self->handleMessage(hwnd, msg, wp, lp);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd_, &ps);
            render();
            EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_SETFOCUS:
            focused_ = true;
            requestRepaint();
            return 0;

        case WM_KILLFOCUS:
            focused_ = false;
            hoverVScroll_ = false;
            hoverHScroll_ = false;
            requestRepaint();
            return 0;

        case WM_TIMER:
            if (wp == kTimerZoomHud) {
                KillTimer(hwnd_, kTimerZoomHud);
                if (showZoomHud_) {
                    showZoomHud_ = false;
                    requestRepaint();
                }
                return 0;
            }
            break;

        case WM_SETCURSOR: {
            if (LOWORD(lp) == HTCLIENT && !thumbnail_) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd_, &pt);
                RECT rc{};
                GetClientRect(hwnd_, &rc);
                bool hasV = false, hasH = false;
                D2D1_RECT_F vTrack{}, vThumb{}, hTrack{}, hThumb{};
                computeScrollbars(std::max<int>(1, rectW(rc)), std::max<int>(1, rectH(rc)),
                                  getDpiScaleForWindow(hwnd_), hasV, vTrack, vThumb, hasH, hTrack, hThumb);
                auto inR = [&](const D2D1_RECT_F& r) {
                    return pt.x >= r.left - 3.0f && pt.x <= r.right + 3.0f &&
                           pt.y >= r.top - 3.0f && pt.y <= r.bottom + 3.0f;
                };
                if ((hasV && inR(vTrack)) || (hasH && inR(hTrack)) || draggingVScroll_ || draggingHScroll_) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
                if (ocrOverlay_.active()) {
                    D2D1_RECT_F rf = clientRectF();
                    if (ocrOverlay_.isCursorHand(pt, rf)) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                    if (ocrOverlay_.isCursorIBeam(pt, rf)) {
                        SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                        return TRUE;
                    }
                }
            }
            break;
        }

        case WM_MBUTTONDOWN: {
            SetFocus(hwnd_);
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            if (!thumbnail_ && (hasVScroll(rectH(rc)) || hasHScroll(rectW(rc)))) {
                panningView_ = true;
                GetCursorPos(&dragStartCursor_);
                panStartViewX_ = viewX_;
                panStartViewY_ = viewY_;
                SetCapture(hwnd_);
            }
            return 0;
        }

        case WM_MBUTTONUP: {
            if (panningView_) {
                panningView_ = false;
                ReleaseCapture();
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd_);
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            const int winW = std::max<int>(1, rectW(rc));
            const int winH = std::max<int>(1, rectH(rc));
            if (!thumbnail_) {
                bool hasV = false, hasH = false;
                D2D1_RECT_F vTrack{}, vThumb{}, hTrack{}, hThumb{};
                computeScrollbars(winW, winH, getDpiScaleForWindow(hwnd_), hasV, vTrack, vThumb, hasH, hTrack, hThumb);
                auto inR = [&](const D2D1_RECT_F& r) {
                    return pt.x >= r.left - 3.0f && pt.x <= r.right + 3.0f &&
                           pt.y >= r.top - 3.0f && pt.y <= r.bottom + 3.0f;
                };
                if (hasV && inR(vTrack)) {
                    draggingVScroll_ = true;
                    const float thumbH = vThumb.bottom - vThumb.top;
                    const float span = std::max(1.0f, (vTrack.bottom - vTrack.top) - thumbH);
                    const float maxViewY = std::max(0.0f, static_cast<float>(img_.height) - static_cast<float>(winH) / scale_);
                    if (pt.y >= vThumb.top && pt.y <= vThumb.bottom) {
                        scrollDragGrabOffset_ = static_cast<float>(pt.y) - vThumb.top;
                    } else {
                        scrollDragGrabOffset_ = thumbH * 0.5f;
                        float frac = std::clamp((static_cast<float>(pt.y) - vTrack.top - scrollDragGrabOffset_) / span, 0.0f, 1.0f);
                        viewY_ = frac * maxViewY;
                    }
                    SetCapture(hwnd_);
                    requestRepaint();
                    return 0;
                }
                if (hasH && inR(hTrack)) {
                    draggingHScroll_ = true;
                    const float thumbW = hThumb.right - hThumb.left;
                    const float span = std::max(1.0f, (hTrack.right - hTrack.left) - thumbW);
                    const float maxViewX = std::max(0.0f, static_cast<float>(img_.width) - static_cast<float>(winW) / scale_);
                    if (pt.x >= hThumb.left && pt.x <= hThumb.right) {
                        scrollDragGrabOffset_ = static_cast<float>(pt.x) - hThumb.left;
                    } else {
                        scrollDragGrabOffset_ = thumbW * 0.5f;
                        float frac = std::clamp((static_cast<float>(pt.x) - hTrack.left - scrollDragGrabOffset_) / span, 0.0f, 1.0f);
                        viewX_ = frac * maxViewX;
                    }
                    SetCapture(hwnd_);
                    requestRepaint();
                    return 0;
                }
                // Alt + 左键：窗口内平移浏览超长/放大图内容
                if ((GetKeyState(VK_MENU) & 0x8000) && (hasV || hasH)) {
                    panningView_ = true;
                    GetCursorPos(&dragStartCursor_);
                    panStartViewX_ = viewX_;
                    panStartViewY_ = viewY_;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
            if (ocrOverlay_.active() && !thumbnail_) {
                OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
                if (ocrOverlay_.onLButtonDown(pt, clientRectF(), getDpiScaleForWindow(hwnd_), act)) {
                    ocrOverlayDragging_ = true;
                    SetCapture(hwnd_);
                    handleOcrOverlayAction(act);
                    requestRepaint();
                    return 0;
                }
            }
            dragging_ = true;
            GetCursorPos(&dragStartCursor_);
            GetWindowRect(hwnd_, &dragStartWin_);
            SetCapture(hwnd_);
            return 0;
        }

        case WM_MOUSEMOVE: {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            RECT rc{};
            GetClientRect(hwnd_, &rc);
            const int winW = std::max<int>(1, rectW(rc));
            const int winH = std::max<int>(1, rectH(rc));
            if (draggingVScroll_) {
                bool hasV = false, hasH = false;
                D2D1_RECT_F vTrack{}, vThumb{}, hTrack{}, hThumb{};
                computeScrollbars(winW, winH, getDpiScaleForWindow(hwnd_), hasV, vTrack, vThumb, hasH, hTrack, hThumb);
                const float thumbH = vThumb.bottom - vThumb.top;
                const float span = std::max(1.0f, (vTrack.bottom - vTrack.top) - thumbH);
                const float maxViewY = std::max(0.0f, static_cast<float>(img_.height) - static_cast<float>(winH) / scale_);
                float frac = std::clamp((static_cast<float>(pt.y) - vTrack.top - scrollDragGrabOffset_) / span, 0.0f, 1.0f);
                viewY_ = frac * maxViewY;
                requestRepaint();
                return 0;
            }
            if (draggingHScroll_) {
                bool hasV = false, hasH = false;
                D2D1_RECT_F vTrack{}, vThumb{}, hTrack{}, hThumb{};
                computeScrollbars(winW, winH, getDpiScaleForWindow(hwnd_), hasV, vTrack, vThumb, hasH, hTrack, hThumb);
                const float thumbW = hThumb.right - hThumb.left;
                const float span = std::max(1.0f, (hTrack.right - hTrack.left) - thumbW);
                const float maxViewX = std::max(0.0f, static_cast<float>(img_.width) - static_cast<float>(winW) / scale_);
                float frac = std::clamp((static_cast<float>(pt.x) - hTrack.left - scrollDragGrabOffset_) / span, 0.0f, 1.0f);
                viewX_ = frac * maxViewX;
                requestRepaint();
                return 0;
            }
            if (panningView_) {
                POINT cur{};
                GetCursorPos(&cur);
                viewX_ = panStartViewX_ - static_cast<float>(cur.x - dragStartCursor_.x) / std::max(0.01f, scale_);
                viewY_ = panStartViewY_ - static_cast<float>(cur.y - dragStartCursor_.y) / std::max(0.01f, scale_);
                clampViewport(winW, winH);
                requestRepaint();
                return 0;
            }
            if (ocrOverlayDragging_ && ocrOverlay_.active() && !thumbnail_) {
                ocrOverlay_.onMouseMove(pt, clientRectF(), getDpiScaleForWindow(hwnd_));
                requestRepaint();
                return 0;
            }
            if (dragging_) {
                POINT cur{};
                GetCursorPos(&cur);
                SetWindowPos(hwnd_, HWND_TOPMOST,
                             dragStartWin_.left + (cur.x - dragStartCursor_.x),
                             dragStartWin_.top + (cur.y - dragStartCursor_.y),
                             0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                return 0;
            }
            if (!thumbnail_) {
                bool hasV = false, hasH = false;
                D2D1_RECT_F vTrack{}, vThumb{}, hTrack{}, hThumb{};
                computeScrollbars(winW, winH, getDpiScaleForWindow(hwnd_), hasV, vTrack, vThumb, hasH, hTrack, hThumb);
                auto inR = [&](const D2D1_RECT_F& r) {
                    return pt.x >= r.left - 3.0f && pt.x <= r.right + 3.0f &&
                           pt.y >= r.top - 3.0f && pt.y <= r.bottom + 3.0f;
                };
                bool hv = hasV && inR(vTrack);
                bool hh = hasH && inR(hTrack);
                if (hv != hoverVScroll_ || hh != hoverHScroll_) {
                    hoverVScroll_ = hv;
                    hoverHScroll_ = hh;
                    requestRepaint();
                }
            }
            if (ocrOverlay_.active() && !thumbnail_) {
                if (ocrOverlay_.onMouseMove(pt, clientRectF(), getDpiScaleForWindow(hwnd_))) {
                    requestRepaint();
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (draggingVScroll_ || draggingHScroll_ || panningView_) {
                draggingVScroll_ = false;
                draggingHScroll_ = false;
                panningView_ = false;
                ReleaseCapture();
                requestRepaint();
                return 0;
            }
            if (ocrOverlayDragging_) {
                ocrOverlayDragging_ = false;
                ReleaseCapture();
                if (ocrOverlay_.active() && !thumbnail_) {
                    POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                    OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
                    ocrOverlay_.onLButtonUp(pt, clientRectF(), getDpiScaleForWindow(hwnd_), hwnd_, act);
                    handleOcrOverlayAction(act);
                }
                requestRepaint();
                return 0;
            }
            if (dragging_) {
                dragging_ = false;
                ReleaseCapture();
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            if (ocrOverlay_.active() && !thumbnail_) {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                if (ocrOverlay_.onLButtonDblClk(pt, clientRectF())) {
                    requestRepaint();
                    return 0;
                }
            }
            toggleThumbnail();
            return 0;
        }

        case WM_RBUTTONUP:
            showMenu();
            return 0;

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (GetKeyState(VK_CONTROL) & 0x8000) {
                int next = static_cast<int>(alpha_) + (delta > 0 ? 18 : -18);
                alpha_ = static_cast<BYTE>(std::clamp(next, 50, 255));
                applyWindowAlpha();
            } else if (!thumbnail_) {
                RECT rc{};
                GetClientRect(hwnd_, &rc);
                const int winW = std::max<int>(1, rectW(rc));
                const int winH = std::max<int>(1, rectH(rc));
                if ((GetKeyState(VK_SHIFT) & 0x8000) && (hasVScroll(winH) || hasHScroll(winW))) {
                    // Shift + 滚轮：在超长/放大图视口内平滑上下/左右翻阅
                    const float dir = (delta > 0) ? -1.0f : 1.0f;
                    if (hasVScroll(winH)) {
                        viewY_ += dir * (static_cast<float>(winH) * 0.18f) / std::max(0.01f, scale_);
                    } else {
                        viewX_ += dir * (static_cast<float>(winW) * 0.18f) / std::max(0.01f, scale_);
                    }
                    clampViewport(winW, winH);
                    requestRepaint();
                } else {
                    POINT anchor{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                    ScreenToClient(hwnd_, &anchor);
                    const float steps = static_cast<float>(delta) / 120.0f;
                    const float factor = std::pow(1.12f, steps);
                    applyScale(scale_ * factor, &anchor, true);
                }
            }
            return 0;
        }

        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ocrOverlay_.active() && !thumbnail_) {
                OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
                if (ocrOverlay_.onKeyDown(wp, ctrl, hwnd_, act)) {
                    handleOcrOverlayAction(act);
                    requestRepaint();
                    return 0;
                }
            }
            if (wp == VK_ESCAPE) {
                mgr_->removePin(this);
                return 0;
            }
            if (!thumbnail_) {
                RECT rc{};
                GetClientRect(hwnd_, &rc);
                const int winW = std::max<int>(1, rectW(rc));
                const int winH = std::max<int>(1, rectH(rc));
                const float stepY = (static_cast<float>(winH) * 0.15f) / std::max(0.01f, scale_);
                const float stepX = (static_cast<float>(winW) * 0.15f) / std::max(0.01f, scale_);
                const float pageY = (static_cast<float>(winH) * 0.85f) / std::max(0.01f, scale_);
                if (wp == VK_DOWN || wp == VK_UP || wp == VK_NEXT || wp == VK_PRIOR ||
                    wp == VK_LEFT || wp == VK_RIGHT || wp == VK_HOME || wp == VK_END) {
                    if (wp == VK_DOWN)       viewY_ += stepY;
                    else if (wp == VK_UP)    viewY_ -= stepY;
                    else if (wp == VK_NEXT)  viewY_ += pageY;
                    else if (wp == VK_PRIOR) viewY_ -= pageY;
                    else if (wp == VK_RIGHT) viewX_ += stepX;
                    else if (wp == VK_LEFT)  viewX_ -= stepX;
                    else if (wp == VK_HOME)  { viewX_ = 0.0f; viewY_ = 0.0f; }
                    else if (wp == VK_END)   { viewY_ = static_cast<float>(img_.height); }
                    clampViewport(winW, winH);
                    requestRepaint();
                    return 0;
                }
                if (wp == VK_OEM_PLUS || wp == VK_ADD) {
                    applyScale(scale_ * 1.15f, nullptr, true);
                    return 0;
                }
                if (wp == VK_OEM_MINUS || wp == VK_SUBTRACT) {
                    applyScale(scale_ / 1.15f, nullptr, true);
                    return 0;
                }
                if (wp == '0' || wp == VK_NUMPAD0) {
                    viewX_ = 0.0f;
                    viewY_ = 0.0f;
                    applyScale(1.0f, nullptr, true);
                    return 0;
                }
            }
            return 0;
        }

        case WM_PIN_OCR_DONE: {
            auto* res = reinterpret_cast<OcrResult*>(lp);
            if (!res) return 0;
            if (!res->ok) {
                if (onNotify_) onNotify_(kAppName, res->error.empty() ? tr(StrId::ErrOcrFail) : res->error.c_str());
            } else if (ocrUseOverlay_) {
                if (res->lines.empty()) {
                    ocrOverlay_.clear();
                    origPreview_.close();
                    if (onNotify_) onNotify_(kAppName, tr(StrId::OcrStatusEmpty));
                } else {
                    if (thumbnail_) toggleThumbnail();
                    ocrOverlay_.loadResult(img_, *res, nullptr, false);
                    if (ocrOverlay_.active()) {
                        RECT wr{};
                        GetWindowRect(hwnd_, &wr);
                        origPreview_.showFor(hInst_, hwnd_, img_, wr);
                    }
                    requestRepaint();
                }
            } else {
                RECT wr{};
                GetWindowRect(hwnd_, &wr);
                showOcrResultPanel(hInst_, hwnd_, *res, wr, true, nullptr);
            }
            delete res;
            return 0;
        }

        case WM_PIN_TRANSLATE_DONE: {
            auto* p = reinterpret_cast<PinTranslatePayload*>(lp);
            if (!p) return 0;
            if (!p->ok) {
                if (onNotify_) onNotify_(kAppName, p->error.empty() ? tr(StrId::ErrTransFail) : p->error.c_str());
            } else if (transUseOverlay_) {
                if (p->ocr.lines.empty()) {
                    ocrOverlay_.clear();
                    origPreview_.close();
                    if (onNotify_) onNotify_(kAppName, tr(StrId::ErrNoTransText));
                } else {
                    if (thumbnail_) toggleThumbnail();
                    lastTransDir_ = p->direction;
                    lastTransText_ = p->translatedText;
                    lastTransBilingual_ = p->bilingualText;
                    lastTransTable_ = p->translatedTableText;
                    lastTransLineCount_ = p->lineCount;
                    lastTransMs_ = p->totalMs;
                    ocrOverlay_.loadResult(img_, p->ocr, &p->translatedParagraphs, true);
                    D2D1_RECT_F rf = clientRectF();
                    const float sx = (img_.width > 0) ? ((rf.right - rf.left) / static_cast<float>(img_.width)) : 1.0f;
                    const float sy = (img_.height > 0) ? ((rf.bottom - rf.top) / static_cast<float>(img_.height)) : 1.0f;
                    if (!ocrOverlay_.isTranslationOverlayClean(sx, sy)) {
                        ocrOverlay_.clear();
                        ocrOverlayDragging_ = false;
                        origPreview_.close();
                        RECT wr{};
                        GetWindowRect(hwnd_, &wr);
                        showTranslateResultPanel(hInst_, hwnd_, p->direction, p->translatedText, p->bilingualText,
                                                 p->lineCount, p->totalMs, wr, true, nullptr, p->translatedTableText);
                        if (onNotify_) onNotify_(kAppName, tr(StrId::ToastTransFallbackPanel));
                    } else if (ocrOverlay_.active()) {
                        RECT wr{};
                        GetWindowRect(hwnd_, &wr);
                        origPreview_.showFor(hInst_, hwnd_, img_, wr);
                    }
                    requestRepaint();
                }
            } else {
                RECT wr{};
                GetWindowRect(hwnd_, &wr);
                showTranslateResultPanel(hInst_, hwnd_, p->direction, p->translatedText, p->bilingualText,
                                         p->lineCount, p->totalMs, wr, true, nullptr, p->translatedTableText);
            }
            delete p;
            return 0;
        }

        case WM_CAPTURECHANGED:
            dragging_ = false;
            draggingVScroll_ = false;
            draggingHScroll_ = false;
            panningView_ = false;
            ocrOverlayDragging_ = false;
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd_, kTimerZoomHud);
            discardRenderTarget();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    PinManager* mgr_ = nullptr;
    HINSTANCE hInst_ = nullptr;
    HWND hwnd_ = nullptr;
    ImageBuffer img_;
    std::function<void(const wchar_t*, const wchar_t*)> onNotify_;

    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<ID2D1DCRenderTarget> dcRt_;
    bool layeredPerPixel_ = false;
    HDC layerDc_ = nullptr;
    HBITMAP layerBmp_ = nullptr;
    HGDIOBJ layerOldBmp_ = nullptr;
    uint8_t* layerBits_ = nullptr;
    int layerW_ = 0;
    int layerH_ = 0;
    std::vector<BitmapTile> baseTiles_;
    bool mipsBuilt_ = false;
    std::vector<ImageBuffer> mipImgs_;
    std::vector<std::vector<BitmapTile>> mipTiles_;

    float scale_ = 1.0f;
    float minScale_ = 0.15f;
    float viewX_ = 0.0f;
    float viewY_ = 0.0f;
    bool showZoomHud_ = false;
    bool hoverVScroll_ = false;
    bool hoverHScroll_ = false;
    bool draggingVScroll_ = false;
    bool draggingHScroll_ = false;
    float scrollDragGrabOffset_ = 0.0f;
    bool panningView_ = false;
    float panStartViewX_ = 0.0f;
    float panStartViewY_ = 0.0f;

    BYTE alpha_ = 255;
    BYTE alphaBeforeClickThrough_ = 0;
    bool thumbnail_ = false;
    bool clickThrough_ = false;
    bool focused_ = false;
    bool dragging_ = false;
    POINT dragStartCursor_{};
    RECT dragStartWin_{};

    OcrOverlayLayer ocrOverlay_;
    PinOrigPreview origPreview_;
    bool ocrOverlayDragging_ = false;
    bool ocrUseOverlay_ = false;
    bool transUseOverlay_ = false;
    std::wstring lastTransDir_;
    std::wstring lastTransText_;
    std::wstring lastTransBilingual_;
    std::wstring lastTransTable_;
    size_t lastTransLineCount_ = 0;
    double lastTransMs_ = 0.0;
};

PinManager::PinManager() = default;

PinManager::~PinManager() {
    closeAll();
}

bool PinManager::createPin(HINSTANCE hInst, const ImageBuffer& img, POINT screenPos,
                           std::function<void(const wchar_t*, const wchar_t*)> onNotify) {
    if (img.empty()) return false;
    auto pin = std::make_unique<PinWindow>(this, hInst, img, std::move(onNotify));
    if (!pin->create(screenPos)) return false;
    hidden_ = false;
    pins_.push_back(std::move(pin));
    return true;
}

void PinManager::removePin(PinWindow* pin) {
    auto it = std::find_if(pins_.begin(), pins_.end(),
                           [pin](const std::unique_ptr<PinWindow>& p) { return p.get() == pin; });
    if (it != pins_.end()) {
        pins_.erase(it);
    }
    if (pins_.empty()) {
        trimWorkingSet();
        if (onAllClosed_) onAllClosed_();
    }
}

void PinManager::toggleAllVisible() {
    if (pins_.empty()) return;
    hidden_ = !hidden_;
    for (auto& p : pins_) p->setVisible(!hidden_);
}

void PinManager::disableAllClickThrough() {
    for (auto& p : pins_) p->setClickThrough(false);
}

void PinManager::closeAll() {
    const bool hadAny = !pins_.empty();
    pins_.clear();
    hidden_ = false;
    trimWorkingSet();
    if (hadAny && onAllClosed_) onAllClosed_();
}

bool PinManager::hasClickThrough() const {
    for (const auto& p : pins_) {
        if (p->isClickThrough()) return true;
    }
    return false;
}

} // namespace yg
