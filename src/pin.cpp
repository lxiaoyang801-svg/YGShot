#include "pin.h"
#include "lang.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include "translate_worker.h"
#include "qr_scanner.h"
#include <thread>

namespace yg {

namespace {

constexpr wchar_t kPinClass[] = L"YGShot_PinWindow";
constexpr UINT WM_PIN_OCR_DONE       = WM_APP + 202;
constexpr UINT WM_PIN_TRANSLATE_DONE = WM_APP + 203;

struct PinTranslatePayload {
    bool ok = false;
    std::wstring error;
    std::wstring direction;
    std::wstring translatedText;
    std::wstring bilingualText;
    size_t lineCount = 0;
    double totalMs = 0.0;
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
                    std::vector<std::wstring> srcLines;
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
                    TranslateBatchResult tr = TranslateClient::instance().translateLines(srcLines);
                    if (!tr.ok) {
                        out->error = tr.error.empty() ? errTransFail : tr.error;
                    } else {
                        out->ok = true;
                        out->direction = tr.direction;
                        out->lineCount = tr.lines.size();
                        out->totalMs = ocr.msFind + ocr.msRead + tr.elapsedMs;
                        for (size_t i = 0; i < tr.lines.size(); ++i) {
                            if (i > 0) {
                                out->translatedText += L"\r\n";
                                out->bilingualText += L"\r\n\r\n";
                            }
                            out->translatedText += tr.lines[i];
                            out->bilingualText += srcLines[i] + L"\r\n→ " + tr.lines[i];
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

        case WM_LBUTTONDOWN:
            SetFocus(hwnd_);
            dragging_ = true;
            GetCursorPos(&dragStartCursor_);
            GetWindowRect(hwnd_, &dragStartWin_);
            SetCapture(hwnd_);
            return 0;

        case WM_MOUSEMOVE:
            if (dragging_) {
                POINT cur{};
                GetCursorPos(&cur);
                SetWindowPos(hwnd_, HWND_TOPMOST,
                             dragStartWin_.left + (cur.x - dragStartCursor_.x),
                             dragStartWin_.top + (cur.y - dragStartCursor_.y),
                             0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
            }
            return 0;

        case WM_LBUTTONUP:
            if (dragging_) {
                dragging_ = false;
                ReleaseCapture();
            }
            return 0;

        case WM_LBUTTONDBLCLK:
            toggleThumbnail();
            return 0;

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
            } else {
                RECT wr{};
                GetWindowRect(hwnd_, &wr);
                showTranslateResultPanel(hInst_, hwnd_, p->direction, p->translatedText, p->bilingualText,
                                         p->lineCount, p->totalMs, wr, true, nullptr);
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
