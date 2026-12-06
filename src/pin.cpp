#include "pin.h"
#include "lang.h"
#include "settings.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include "ocr_overlay_layer.h"
#include "translate_worker.h"
#include "qr_scanner.h"
#include <windowsx.h>
#include <thread>

namespace yg {

namespace {

constexpr wchar_t kPinClass[] = L"YGShot_PinWindow";
constexpr wchar_t kPinOrigClass[] = L"YGShot_PinOrigPreview";
constexpr UINT WM_PIN_OCR_DONE       = WM_APP + 202;
constexpr UINT WM_PIN_TRANSLATE_DONE = WM_APP + 203;

// 贴图窗口开启原图覆盖时的旁侧「原图对照」无焦点浮窗（参考 Snow Shot OriginalImagePreviewWindow）
class PinOrigPreview {
public:
    ~PinOrigPreview() { close(); }

    void close() {
        bmp_.Reset();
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
        const int targetImgW = std::max(24, rectW(pinRect));
        const int targetImgH = std::max(24, rectH(pinRect));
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
        if (rt_ && bmp_) return true;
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
        D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        if (FAILED(rt_->CreateBitmap(D2D1::SizeU(img_.width, img_.height),
                                     img_.pixels.data(), static_cast<UINT32>(img_.stride()),
                                     bmpProps, &bmp_))) {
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
        rt_->DrawBitmap(bmp_.Get(), imgR, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        rt_->DrawRectangle(imgR, bdBr.Get(), 1.0f);
        rt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, w - 0.5f, h - 0.5f), bdBr.Get(), 1.2f);
        if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
            bmp_.Reset();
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
            bmp_.Reset();
            rt_.Reset();
            return 0;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    HWND hwnd_ = nullptr;
    ImageBuffer img_;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<ID2D1Bitmap> bmp_;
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

        int w = std::max(24, img_.width);
        int h = std::max(24, img_.height);

        // 若贴图大于当前显示器 85%，初始自动适配缩放
        HMONITOR mon = MonitorFromPoint(screenPos, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (mon && GetMonitorInfoW(mon, &mi)) {
            int maxW = static_cast<int>(rectW(mi.rcWork) * 0.85f);
            int maxH = static_cast<int>(rectH(mi.rcWork) * 0.85f);
            if (w > maxW || h > maxH) {
                scale_ = std::min(static_cast<float>(maxW) / w, static_cast<float>(maxH) / h);
                w = std::max(32, static_cast<int>(std::round(img_.width * scale_)));
                h = std::max(32, static_cast<int>(std::round(img_.height * scale_)));
            }
            screenPos.x = std::clamp<int>(screenPos.x, mi.rcWork.left, std::max<int>(mi.rcWork.left, mi.rcWork.right - w));
            screenPos.y = std::clamp<int>(screenPos.y, mi.rcWork.top, std::max<int>(mi.rcWork.top, mi.rcWork.bottom - h));
        }

        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
            kPinClass, L"YGShot Pin",
            WS_POPUP,
            screenPos.x, screenPos.y, w, h,
            nullptr, nullptr, hInst_, this);
        if (!hwnd_) return false;

        SetLayeredWindowAttributes(hwnd_, 0, alpha_, LWA_ALPHA);
        ShowWindow(hwnd_, SW_SHOW);
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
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
            if (alpha_ > 170) {
                alpha_ = 165;
                SetLayeredWindowAttributes(hwnd_, 0, alpha_, LWA_ALPHA);
            }
            if (onNotify_) onNotify_(kAppName, tr(StrId::PinClickThroughHint));
        } else {
            ex &= ~WS_EX_TRANSPARENT;
            if (alpha_ < 220) {
                alpha_ = 255;
                SetLayeredWindowAttributes(hwnd_, 0, alpha_, LWA_ALPHA);
            }
        }
        SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, ex);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    bool isClickThrough() const { return clickThrough_; }

private:
    bool ensureRenderTarget() {
        if (rt_ && bmp_) return true;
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

        D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        if (FAILED(rt_->CreateBitmap(D2D1::SizeU(img_.width, img_.height),
                                     img_.pixels.data(), static_cast<UINT32>(img_.stride()),
                                     bmpProps, &bmp_))) {
            rt_.Reset();
            return false;
        }
        return true;
    }

    void discardRenderTarget() {
        bmp_.Reset();
        rt_.Reset();
    }

    void render() {
        if (!ensureRenderTarget()) return;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        float w = static_cast<float>(rectW(rc));
        float h = static_cast<float>(rectH(rc));

        rt_->BeginDraw();
        rt_->DrawBitmap(bmp_.Get(), D2D1::RectF(0, 0, w, h), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);

        // 原图沉浸式 OCR / 翻译覆盖层（仅屏幕实时叠加，复制/保存贴图仍输出干净原图）
        if (ocrOverlay_.active() && !thumbnail_) {
            ocrOverlay_.render(rt_.Get(), D2D1::RectF(0, 0, w, h), getDpiScaleForWindow(hwnd_));
        }

        // 精细边框区分焦点/穿透/普通状态
        ComPtr<ID2D1SolidColorBrush> borderBr;
        uint32_t borderCol = clickThrough_ ? 0xF59E0B : (focused_ ? 0x38BDF8 : 0x64748B);
        if (SUCCEEDED(rt_->CreateSolidColorBrush(colorFromRGB(borderCol, 0.9f), &borderBr))) {
            rt_->DrawRectangle(D2D1::RectF(1.0f, 1.0f, w - 1.0f, h - 1.0f), borderBr.Get(), 2.0f);
        }
        if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
            discardRenderTarget();
        }
    }

    void applySize(int newW, int newH, bool keepCenter = true) {
        newW = std::clamp(newW, 24, 4096);
        newH = std::clamp(newH, 24, 4096);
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
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void toggleThumbnail() {
        thumbnail_ = !thumbnail_;
        if (thumbnail_) {
            origPreview_.close();
            applySize(80, 80, false);
        } else {
            applySize(static_cast<int>(std::round(img_.width * scale_)),
                      static_cast<int>(std::round(img_.height * scale_)), false);
        }
    }

    void showMenu() {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, IDM_PIN_COPY,          tr(StrId::PinMenuCopy));
        AppendMenuW(menu, MF_STRING, IDM_PIN_SAVE,          tr(StrId::PinMenuSave));
        AppendMenuW(menu, MF_STRING, IDM_PIN_OCR,           tr(StrId::PinMenuOcr));
        AppendMenuW(menu, MF_STRING, IDM_PIN_TRANSLATE,     tr(StrId::PinMenuTranslate));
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
            copyImageToClipboard(hwnd_, img_);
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
            ImageBuffer imgCopy = img_;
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
            transUseOverlay_ = getActiveAppSettings().ocrOverlayMode;
            if (!transUseOverlay_) {
                ocrOverlay_.clear();
                ocrOverlayDragging_ = false;
                origPreview_.close();
            }
            ImageBuffer imgCopy = img_;
            HWND target = hwnd_;
            float dpi = getDpiScaleForWindow(hwnd_);
            const wchar_t* errOcrFail    = tr(StrId::ErrOcrFail);
            const wchar_t* errNoTransTxt = tr(StrId::ErrNoTransText);
            const wchar_t* errTransFail  = tr(StrId::ErrTransFail);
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
            scale_ = 1.0f;
            applySize(img_.width, img_.height, true);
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
        return D2D1::RectF(0.0f, 0.0f, static_cast<float>(rectW(rc)), static_cast<float>(rectH(rc)));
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
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if (act == OcrOverlayLayer::Action::Closed) {
            ocrOverlayDragging_ = false;
            origPreview_.close();
            InvalidateRect(hwnd_, nullptr, FALSE);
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
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_KILLFOCUS:
            focused_ = false;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;

        case WM_SETCURSOR: {
            if (LOWORD(lp) == HTCLIENT && ocrOverlay_.active() && !thumbnail_) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd_, &pt);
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
            break;
        }

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd_);
            if (ocrOverlay_.active() && !thumbnail_) {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
                if (ocrOverlay_.onLButtonDown(pt, clientRectF(), getDpiScaleForWindow(hwnd_), act)) {
                    ocrOverlayDragging_ = true;
                    SetCapture(hwnd_);
                    handleOcrOverlayAction(act);
                    InvalidateRect(hwnd_, nullptr, FALSE);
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
            if (ocrOverlayDragging_ && ocrOverlay_.active() && !thumbnail_) {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ocrOverlay_.onMouseMove(pt, clientRectF(), getDpiScaleForWindow(hwnd_));
                InvalidateRect(hwnd_, nullptr, FALSE);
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
            if (ocrOverlay_.active() && !thumbnail_) {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                if (ocrOverlay_.onMouseMove(pt, clientRectF(), getDpiScaleForWindow(hwnd_))) {
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (ocrOverlayDragging_) {
                ocrOverlayDragging_ = false;
                ReleaseCapture();
                if (ocrOverlay_.active() && !thumbnail_) {
                    POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                    OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
                    ocrOverlay_.onLButtonUp(pt, clientRectF(), getDpiScaleForWindow(hwnd_), hwnd_, act);
                    handleOcrOverlayAction(act);
                }
                InvalidateRect(hwnd_, nullptr, FALSE);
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
                    InvalidateRect(hwnd_, nullptr, FALSE);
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
                SetLayeredWindowAttributes(hwnd_, 0, alpha_, LWA_ALPHA);
            } else if (!thumbnail_) {
                float factor = (delta > 0) ? 1.1f : (1.0f / 1.1f);
                scale_ = std::clamp(scale_ * factor, 0.15f, 5.0f);
                applySize(static_cast<int>(std::round(img_.width * scale_)),
                          static_cast<int>(std::round(img_.height * scale_)), true);
            }
            return 0;
        }

        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            if (ocrOverlay_.active() && !thumbnail_) {
                OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
                if (ocrOverlay_.onKeyDown(wp, ctrl, hwnd_, act)) {
                    handleOcrOverlayAction(act);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
            }
            if (wp == VK_ESCAPE) {
                mgr_->removePin(this);
                return 0;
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
                    InvalidateRect(hwnd_, nullptr, FALSE);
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
                    InvalidateRect(hwnd_, nullptr, FALSE);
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

        case WM_DESTROY:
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
    ComPtr<ID2D1Bitmap> bmp_;

    float scale_ = 1.0f;
    BYTE alpha_ = 255;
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
    pins_.clear();
    hidden_ = false;
    trimWorkingSet();
}

bool PinManager::hasClickThrough() const {
    for (const auto& p : pins_) {
        if (p->isClickThrough()) return true;
    }
    return false;
}

} // namespace yg
