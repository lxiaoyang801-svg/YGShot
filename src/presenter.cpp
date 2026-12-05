#include "presenter.h"
#include "annotation.h"
#include "capture.h"
#include "lang.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <imm.h>

namespace yg {

namespace {

constexpr wchar_t kPresCanvasClass[]     = L"YGShot_PresenterCanvas";
constexpr wchar_t kPresBarClass[]        = L"YGShot_PresenterBar";
constexpr wchar_t kPresSubBarClass[]     = L"YGShot_PresenterSubBar";
constexpr wchar_t kPresOutlineBarClass[] = L"YGShot_PresenterOutlineBar";
constexpr UINT_PTR kTimerAnim = 1;
constexpr int kHkPresExit       = 9102;

constexpr uint32_t kPalette[7] = {
    0xEF4444, // 红
    0xF59E0B, // 橙
    0x22C55E, // 绿
    0x3B82F6, // 蓝
    0xA855F7, // 紫
    0xFFFFFF, // 白
    0x111827, // 黑
};

constexpr uint32_t kOutlinePalette[7] = {
    0xFFFFFF, // 白
    0x111827, // 黑
    0xEF4444, // 红
    0xF59E0B, // 橙
    0x22C55E, // 绿
    0x3B82F6, // 蓝
    0xA855F7, // 紫
};

float distPointToSegment2D(D2D1_POINT_2F p, D2D1_POINT_2F a, D2D1_POINT_2F b) {
    float vx = b.x - a.x, vy = b.y - a.y;
    float len2 = vx * vx + vy * vy;
    if (len2 < 1e-4f) return std::hypot(p.x - a.x, p.y - a.y);
    float t = std::clamp(((p.x - a.x) * vx + (p.y - a.y) * vy) / len2, 0.0f, 1.0f);
    return std::hypot(p.x - (a.x + t * vx), p.y - (a.y + t * vy));
}

PresenterSession* gActivePresenter = nullptr;

using PfnDCompositionCreateDevice = HRESULT(WINAPI*)(IDXGIDevice*, REFIID, void**);

PfnDCompositionCreateDevice loadDCompositionCreateDevice() {
    static bool tried = false;
    static PfnDCompositionCreateDevice fn = nullptr;
    if (!tried) {
        tried = true;
        HMODULE mod = LoadLibraryW(L"dcomp.dll");
        if (mod) {
            fn = reinterpret_cast<PfnDCompositionCreateDevice>(
                GetProcAddress(mod, "DCompositionCreateDevice"));
        }
    }
    return fn;
}

std::wstring vkToDisplayName(DWORD vk) {
    if (vk >= 'A' && vk <= 'Z') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= '0' && vk <= '9') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    switch (vk) {
    case VK_RETURN:  return L"Enter";
    case VK_ESCAPE:  return L"Esc";
    case VK_TAB:     return L"Tab";
    case VK_SPACE:   return L"Space";
    case VK_BACK:    return L"Backspace";
    case VK_DELETE:  return L"Del";
    case VK_LEFT:    return L"←";
    case VK_RIGHT:   return L"→";
    case VK_UP:      return L"↑";
    case VK_DOWN:    return L"↓";
    case VK_HOME:    return L"Home";
    case VK_END:     return L"End";
    case VK_PRIOR:   return L"PgUp";
    case VK_NEXT:    return L"PgDn";
    case VK_OEM_PLUS:   return L"+";
    case VK_OEM_MINUS:  return L"-";
    case VK_OEM_COMMA:  return L",";
    case VK_OEM_PERIOD: return L".";
    case VK_OEM_2:      return L"/";
    default: return {};
    }
}

void applyMosaicInPlace(ImageBuffer& img, int block) {
    if (img.empty()) return;
    block = std::clamp(block, 6, 44);
    for (int by = 0; by < img.height; by += block) {
        int bh = std::min(block, img.height - by);
        for (int bx = 0; bx < img.width; bx += block) {
            int bw = std::min(block, img.width - bx);
            uint64_t sb = 0, sg = 0, sr = 0;
            int cnt = 0;
            for (int y = by; y < by + bh; ++y) {
                const uint8_t* row = img.pixels.data() + (static_cast<size_t>(y) * img.width + bx) * 4;
                for (int x = 0; x < bw; ++x) {
                    sb += row[x * 4 + 0];
                    sg += row[x * 4 + 1];
                    sr += row[x * 4 + 2];
                    ++cnt;
                }
            }
            if (cnt <= 0) continue;
            uint8_t b = static_cast<uint8_t>(sb / cnt);
            uint8_t g = static_cast<uint8_t>(sg / cnt);
            uint8_t r = static_cast<uint8_t>(sr / cnt);
            for (int y = by; y < by + bh; ++y) {
                uint8_t* row = img.pixels.data() + (static_cast<size_t>(y) * img.width + bx) * 4;
                for (int x = 0; x < bw; ++x) {
                    row[x * 4 + 0] = b;
                    row[x * 4 + 1] = g;
                    row[x * 4 + 2] = r;
                    row[x * 4 + 3] = 255;
                }
            }
        }
    }
}

void applyBoxBlurInPlace(ImageBuffer& img, int radius) {
    if (img.empty() || img.width <= 1 || img.height <= 1) return;
    const int w = img.width, h = img.height;
    radius = std::clamp(radius, 3, std::max(3, std::min(w, h) / 2));
    std::vector<uint8_t> tmp(img.pixels.size());
    for (int iter = 0; iter < 3; ++iter) {
        for (int y = 0; y < h; ++y) {
            int sb = 0, sg = 0, sr = 0;
            int win = radius * 2 + 1;
            const uint8_t* row = img.pixels.data() + static_cast<size_t>(y) * w * 4;
            uint8_t* dst = tmp.data() + static_cast<size_t>(y) * w * 4;
            for (int k = -radius; k <= radius; ++k) {
                int x = std::clamp(k, 0, w - 1);
                sb += row[x * 4 + 0]; sg += row[x * 4 + 1]; sr += row[x * 4 + 2];
            }
            for (int x = 0; x < w; ++x) {
                dst[x * 4 + 0] = static_cast<uint8_t>(sb / win);
                dst[x * 4 + 1] = static_cast<uint8_t>(sg / win);
                dst[x * 4 + 2] = static_cast<uint8_t>(sr / win);
                dst[x * 4 + 3] = 255;
                int xOut = std::clamp(x - radius, 0, w - 1);
                int xIn  = std::clamp(x + radius + 1, 0, w - 1);
                sb += row[xIn * 4 + 0] - row[xOut * 4 + 0];
                sg += row[xIn * 4 + 1] - row[xOut * 4 + 1];
                sr += row[xIn * 4 + 2] - row[xOut * 4 + 2];
            }
        }
        for (int x = 0; x < w; ++x) {
            int sb = 0, sg = 0, sr = 0;
            int win = radius * 2 + 1;
            for (int k = -radius; k <= radius; ++k) {
                int y = std::clamp(k, 0, h - 1);
                const uint8_t* p = tmp.data() + (static_cast<size_t>(y) * w + x) * 4;
                sb += p[0]; sg += p[1]; sr += p[2];
            }
            for (int y = 0; y < h; ++y) {
                uint8_t* d = img.pixels.data() + (static_cast<size_t>(y) * w + x) * 4;
                d[0] = static_cast<uint8_t>(sb / win);
                d[1] = static_cast<uint8_t>(sg / win);
                d[2] = static_cast<uint8_t>(sr / win);
                d[3] = 255;
                int yOut = std::clamp(y - radius, 0, h - 1);
                int yIn  = std::clamp(y + radius + 1, 0, h - 1);
                const uint8_t* pOut = tmp.data() + (static_cast<size_t>(yOut) * w + x) * 4;
                const uint8_t* pIn  = tmp.data() + (static_cast<size_t>(yIn) * w + x) * 4;
                sb += pIn[0] - pOut[0];
                sg += pIn[1] - pOut[1];
                sr += pIn[2] - pOut[2];
            }
        }
    }
}

void drawVectorGlyphD2D(ID2D1RenderTarget* rt, const D2D1_RECT_F& rc, int iconType, D2D1_COLOR_F color, float dpi) {
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt->CreateSolidColorBrush(color, &br))) return;
    const float cx = (rc.left + rc.right) * 0.5f;
    const float cy = (rc.top + rc.bottom) * 0.5f;
    const float minDim = std::min(rc.right - rc.left, rc.bottom - rc.top);
    const float s = std::min(7.0f * dpi, minDim * 0.27f);
    const float sw = (s < 6.4f * dpi) ? (1.6f * dpi) : (1.8f * dpi);

    switch (iconType) {
    case 0: // Rect
        rt->DrawRectangle(D2D1::RectF(cx - s, cy - s * 0.78f, cx + s, cy + s * 0.78f), br.Get(), sw);
        break;
    case 1: // Ellipse
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s, s * 0.78f), br.Get(), sw);
        break;
    case 2: // Arrow
        rt->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.7f), D2D1::Point2F(cx + s, cy - s * 0.7f), br.Get(), sw);
        rt->DrawLine(D2D1::Point2F(cx + s, cy - s * 0.7f), D2D1::Point2F(cx + s * 0.1f, cy - s * 0.7f), br.Get(), sw);
        rt->DrawLine(D2D1::Point2F(cx + s, cy - s * 0.7f), D2D1::Point2F(cx + s, cy + s * 0.2f), br.Get(), sw);
        break;
    case 7: // Line
        rt->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.7f), D2D1::Point2F(cx + s, cy - s * 0.7f), br.Get(), sw);
        break;
    case 3: // Pen
        rt->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.6f), D2D1::Point2F(cx - s * 0.2f, cy - s * 0.6f), br.Get(), sw);
        rt->DrawLine(D2D1::Point2F(cx - s * 0.2f, cy - s * 0.6f), D2D1::Point2F(cx + s * 0.3f, cy + s * 0.4f), br.Get(), sw);
        rt->DrawLine(D2D1::Point2F(cx + s * 0.3f, cy + s * 0.4f), D2D1::Point2F(cx + s, cy - s * 0.5f), br.Get(), sw);
        break;
    case 4: // Highlighter
        rt->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.3f), D2D1::Point2F(cx + s, cy - s * 0.3f), br.Get(), 4.2f * dpi);
        break;
    case 5: { // Mosaic
        float c = s * 0.66f;
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 3; ++k)
                if ((r + k) % 2 == 0)
                    rt->FillRectangle(D2D1::RectF(cx - s + k * c, cy - s + r * c,
                                                  cx - s + (k + 1) * c, cy - s + (r + 1) * c), br.Get());
        break;
    }
    case 6: // Blur
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.9f, s * 0.9f), br.Get(), sw * 0.85f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.45f, s * 0.45f), br.Get());
        break;
    case 8: { // Magnifier
        float lx = cx - s * 0.18f;
        float ly = cy - s * 0.18f;
        float lr = s * 0.68f;
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(lx, ly), lr, lr), br.Get(), sw);
        rt->DrawLine(D2D1::Point2F(lx + lr * 0.72f, ly + lr * 0.72f),
                     D2D1::Point2F(cx + s * 0.95f, cy + s * 0.95f), br.Get(), sw * 1.15f);
        float p = lr * 0.44f;
        rt->DrawLine(D2D1::Point2F(lx - p, ly), D2D1::Point2F(lx + p, ly), br.Get(), sw * 0.8f);
        rt->DrawLine(D2D1::Point2F(lx, ly - p), D2D1::Point2F(lx, ly + p), br.Get(), sw * 0.8f);
        break;
    }
    case 9: // MaskBrush（圆形笔刷涂抹）
        rt->DrawLine(D2D1::Point2F(cx - s * 0.85f, cy + s * 0.45f), D2D1::Point2F(cx - s * 0.15f, cy - s * 0.45f), br.Get(), sw * 1.15f);
        rt->DrawLine(D2D1::Point2F(cx - s * 0.15f, cy - s * 0.45f), D2D1::Point2F(cx + s * 0.45f, cy + s * 0.35f), br.Get(), sw * 1.15f);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + s * 0.72f, cy - s * 0.25f), s * 0.34f, s * 0.34f), br.Get());
        break;
    case 10: { // MaskRect（虚线框选矩形打码）
        ComPtr<ID2D1StrokeStyle> ds;
        D2D1_STROKE_STYLE_PROPERTIES dsp = D2D1::StrokeStyleProperties();
        dsp.dashStyle = D2D1_DASH_STYLE_DASH;
        gfx().d2d->CreateStrokeStyle(dsp, nullptr, 0, &ds);
        rt->DrawRectangle(D2D1::RectF(cx - s * 0.95f, cy - s * 0.78f, cx + s * 0.95f, cy + s * 0.78f), br.Get(), sw * 0.9f, ds.Get());
        rt->FillRectangle(D2D1::RectF(cx - s * 0.42f, cy - s * 0.32f, cx + s * 0.42f, cy + s * 0.32f), br.Get());
        break;
    }
    default:
        break;
    }
}

} // namespace

struct PresenterSession::GpuCanvas {
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dCtx;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<IDCompositionDevice> dcompDev;
    ComPtr<IDCompositionTarget> dcompTarget;
    ComPtr<IDCompositionVisual> dcompVisual;
    ComPtr<ID2D1Device> d2dDevice;
    ComPtr<ID2D1DeviceContext> d2dCtx;
    ComPtr<ID2D1Bitmap1> targetBmp;
    int width = 0;
    int height = 0;

    void release() {
        if (d2dCtx) d2dCtx->SetTarget(nullptr);
        targetBmp.Reset();
        d2dCtx.Reset();
        d2dDevice.Reset();
        if (dcompVisual) dcompVisual->SetContent(nullptr);
        if (dcompTarget) dcompTarget->SetRoot(nullptr);
        if (dcompDev) dcompDev->Commit();
        dcompVisual.Reset();
        dcompTarget.Reset();
        dcompDev.Reset();
        swapChain.Reset();
        d3dCtx.Reset();
        d3dDevice.Reset();
        width = 0;
        height = 0;
    }

    ~GpuCanvas() {
        release();
    }
};

PresenterSession::PresenterSession() = default;

PresenterSession::~PresenterSession() {
    stop();
}

bool PresenterSession::start(HINSTANCE hInst, std::function<void()> onClosed) {
    if (active_) {
        stop();
        return true;
    }
    if (!gfx().init()) return false;

    hInst_ = hInst;
    onClosed_ = std::move(onClosed);

    virtualBounds_.left   = GetSystemMetrics(SM_XVIRTUALSCREEN);
    virtualBounds_.top    = GetSystemMetrics(SM_YVIRTUALSCREEN);
    virtualBounds_.right  = virtualBounds_.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    virtualBounds_.bottom = virtualBounds_.top  + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (rectW(virtualBounds_) <= 0 || rectH(virtualBounds_) <= 0) return false;

    POINT cur{};
    GetCursorPos(&cur);
    cursorLocal_ = POINT{ cur.x - virtualBounds_.left, cur.y - virtualBounds_.top };
    dpi_ = getDpiScaleForPoint(cur);

    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    primaryMon_ = (mon && GetMonitorInfoW(mon, &mi)) ? mi.rcWork : virtualBounds_;

    tool_ = Tool::Laser;
    prevTool_ = Tool::Laser;
    board_ = BoardMode::Transparent;
    clickThrough_ = false;
    showRipple_ = true;
    showKeyOsd_ = true;
    drawing_ = false;
    items_.clear();
    undoStack_.clear();
    redoStack_.clear();
    laserTrail_.clear();
    ripples_.clear();
    keyOsdText_.clear();
    keyOsdUntil_ = 0;
    hoverMain_ = downMain_ = hoverSub_ = downSub_ = hoverOutline_ = downOutline_ = -1;
    hoverSlider_ = draggingSlider_ = hoverOutlineSlider_ = draggingOutlineSlider_ = sliderUndoPushed_ = false;
    selectedItem_ = hoverItem_ = -1;
    movingItem_ = resizingTextItem_ = itemDragUndoPushed_ = false;
    textEditing_ = false;
    textEditIdx_ = -1;
    textBuf_.clear();
    textCaret_ = textAnchor_ = 0;
    textSelecting_ = false;
    textDraggingBox_ = false;
    textResizingBox_ = false;
    dirty_ = true;

    WNDCLASSEXW wc1{};
    wc1.cbSize = sizeof(wc1);
    wc1.style = CS_DBLCLKS;
    wc1.lpfnWndProc = canvasWndProc;
    wc1.hInstance = hInst_;
    wc1.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    wc1.lpszClassName = kPresCanvasClass;
    RegisterClassExW(&wc1);

    WNDCLASSEXW wc2{};
    wc2.cbSize = sizeof(wc2);
    wc2.lpfnWndProc = barWndProc;
    wc2.hInstance = hInst_;
    wc2.hCursor = LoadCursorW(nullptr, IDC_HAND);
    wc2.lpszClassName = kPresBarClass;
    RegisterClassExW(&wc2);

    WNDCLASSEXW wc3{};
    wc3.cbSize = sizeof(wc3);
    wc3.lpfnWndProc = subBarWndProc;
    wc3.hInstance = hInst_;
    wc3.hCursor = LoadCursorW(nullptr, IDC_HAND);
    wc3.lpszClassName = kPresSubBarClass;
    RegisterClassExW(&wc3);

    WNDCLASSEXW wc4{};
    wc4.cbSize = sizeof(wc4);
    wc4.lpfnWndProc = outlineBarWndProc;
    wc4.hInstance = hInst_;
    wc4.hCursor = LoadCursorW(nullptr, IDC_HAND);
    wc4.lpszClassName = kPresOutlineBarClass;
    RegisterClassExW(&wc4);

    // 优先使用 WS_EX_NOREDIRECTIONBITMAP + D3D11/Direct2D/DirectComposition 全 GPU 硬件加速透明画布；
    // 若在老旧显卡/虚拟机/无 DComp 环境下初始化失败，自动无缝回退至 WS_EX_LAYERED 软件管线
    useGpuCanvas_ = false;
    gpuFallbackActive_ = false;
    canvasHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP,
        kPresCanvasClass, L"YGShot Canvas",
        WS_POPUP,
        virtualBounds_.left, virtualBounds_.top,
        rectW(virtualBounds_), rectH(virtualBounds_),
        nullptr, nullptr, hInst_, this);
    if (canvasHwnd_ && initGpuSurface() && ensureSurface()) {
        useGpuCanvas_ = true;
    } else {
        releaseSurface();
        if (canvasHwnd_) {
            DestroyWindow(canvasHwnd_);
            canvasHwnd_ = nullptr;
        }
        gpuFallbackActive_ = true;
        canvasHwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
            kPresCanvasClass, L"YGShot Canvas",
            WS_POPUP,
            virtualBounds_.left, virtualBounds_.top,
            rectW(virtualBounds_), rectH(virtualBounds_),
            nullptr, nullptr, hInst_, this);
        if (!canvasHwnd_ || !ensureSurface()) {
            stop();
            return false;
        }
    }

    barW_ = px(16.0f) + MbCount * px(34.0f);
    barH_ = px(40.0f);
    int bx = primaryMon_.left + (rectW(primaryMon_) - barW_) / 2;
    int by = primaryMon_.bottom - barH_ - px(20.0f);
    barHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kPresBarClass, L"YGShot Bar",
        WS_POPUP,
        bx, by, barW_, barH_,
        canvasHwnd_, nullptr, hInst_, this);
    if (!barHwnd_) {
        stop();
        return false;
    }

    subBarH_ = px(36.0f);
    subBarHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kPresSubBarClass, L"YGShot SubBar",
        WS_POPUP,
        bx, by - subBarH_ - px(8.0f), px(200.0f), subBarH_,
        canvasHwnd_, nullptr, hInst_, this);

    outlineBarH_ = px(36.0f);
    outlineBarHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kPresOutlineBarClass, L"YGShot OutlineBar",
        WS_POPUP,
        bx, by - subBarH_ - outlineBarH_ - px(14.0f), px(200.0f), outlineBarH_,
        canvasHwnd_, nullptr, hInst_, this);

    int cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(barHwnd_, 33, &cornerPref, sizeof(cornerPref));
    if (subBarHwnd_) DwmSetWindowAttribute(subBarHwnd_, 33, &cornerPref, sizeof(cornerPref));
    if (outlineBarHwnd_) DwmSetWindowAttribute(outlineBarHwnd_, 33, &cornerPref, sizeof(cornerPref));

    active_ = true;
    gActivePresenter = this;

    mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, mouseHookProc, hInst_, 0);
    keyHook_   = SetWindowsHookExW(WH_KEYBOARD_LL, keyHookProc, hInst_, 0);

    RegisterHotKey(barHwnd_, kHkPresExit, 0, VK_ESCAPE);

    layoutSubBar();
    renderCanvas();
    ShowWindow(canvasHwnd_, SW_SHOW);
    ShowWindow(barHwnd_, SW_SHOWNOACTIVATE);
    if (subBarHwnd_ && !clickThrough_) ShowWindow(subBarHwnd_, SW_SHOWNOACTIVATE);
    SetWindowPos(barHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (subBarHwnd_) SetWindowPos(subBarHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetTimer(barHwnd_, kTimerAnim, 16, nullptr);
    return true;
}

void PresenterSession::stop() {
    if (!active_ && !canvasHwnd_ && !barHwnd_ && !subBarHwnd_ && !outlineBarHwnd_ && !mouseHook_ && !keyHook_) return;
    textEditing_ = false;
    textSelecting_ = false;
    textDraggingBox_ = false;
    textResizingBox_ = false;
    textBuf_.clear();
    selectedItem_ = hoverItem_ = -1;
    movingItem_ = resizingTextItem_ = false;
    active_ = false;
    if (gActivePresenter == this) gActivePresenter = nullptr;

    if (mouseHook_) { UnhookWindowsHookEx(mouseHook_); mouseHook_ = nullptr; }
    if (keyHook_)   { UnhookWindowsHookEx(keyHook_);   keyHook_ = nullptr; }

    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerAnim);
        UnregisterHotKey(barHwnd_, kHkPresExit);
    }
    // 先销毁 3 个悬浮工具条，再解绑 DirectComposition / 释放 GPU 资源，最后销毁主画布窗口（防失效 HWND 上 Commit）
    for (HWND* p : { &outlineBarHwnd_, &subBarHwnd_, &barHwnd_ }) {
        if (*p) {
            HWND h = *p;
            *p = nullptr;
            DestroyWindow(h);
        }
    }

    releaseSurface();

    if (canvasHwnd_) {
        HWND h = canvasHwnd_;
        canvasHwnd_ = nullptr;
        DestroyWindow(h);
    }
    desktopSnap_.reset();
    desktopSnapDirty_ = true;
    items_.clear(); items_.shrink_to_fit();
    undoStack_.clear(); undoStack_.shrink_to_fit();
    redoStack_.clear(); redoStack_.shrink_to_fit();
    laserTrail_.clear();
    ripples_.clear();
    subBtns_.clear();
    outlineBtns_.clear();
    keyOsdText_.clear();

    if (onClosed_) {
        auto fn = std::move(onClosed_);
        onClosed_ = nullptr;
        fn();
    }
}

bool PresenterSession::initGpuSurface() {
    if (!canvasHwnd_ || !gfx().init()) return false;
    const int w = rectW(virtualBounds_);
    const int h = rectH(virtualBounds_);
    if (w <= 0 || h <= 0) return false;

    auto pfnCreateDComp = loadDCompositionCreateDevice();
    if (!pfnCreateDComp) return false;

    // 复用全局同一个 ID2D1Factory 实例，确保所有 PathGeometry / StrokeStyle 同源无跨工厂错误
    ComPtr<ID2D1Factory1> factory1;
    if (FAILED(gfx().d2d.As(&factory1)) || !factory1) return false;

    auto g = std::make_unique<GpuCanvas>();
    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3,
        D3D_FEATURE_LEVEL_9_1,
    };
    D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION, &g->d3dDevice, &gotLevel, &g->d3dCtx);
    if (FAILED(hr) || !g->d3dDevice || !g->d3dCtx) return false;

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> dxgiFactory2;
    if (FAILED(g->d3dDevice.As(&dxgiDevice)) || !dxgiDevice) return false;
    if (FAILED(dxgiDevice->GetAdapter(&adapter)) || !adapter) return false;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&dxgiFactory2))) || !dxgiFactory2) return false;

    if (FAILED(factory1->CreateDevice(dxgiDevice.Get(), &g->d2dDevice)) || !g->d2dDevice) return false;
    if (FAILED(g->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g->d2dCtx)) || !g->d2dCtx) return false;
    g->d2dCtx->SetDpi(96.0f, 96.0f);

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = static_cast<UINT>(w);
    scDesc.Height = static_cast<UINT>(h);
    scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.Scaling = DXGI_SCALING_STRETCH;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    if (FAILED(dxgiFactory2->CreateSwapChainForComposition(g->d3dDevice.Get(), &scDesc, nullptr, &g->swapChain)) ||
        !g->swapChain) {
        return false;
    }

    ComPtr<IDXGISurface> backBuf;
    if (FAILED(g->swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuf))) || !backBuf) return false;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(g->d2dCtx->CreateBitmapFromDxgiSurface(backBuf.Get(), &bp, &g->targetBmp)) || !g->targetBmp) {
        return false;
    }
    g->d2dCtx->SetTarget(g->targetBmp.Get());

    if (FAILED(pfnCreateDComp(dxgiDevice.Get(), IID_PPV_ARGS(&g->dcompDev))) || !g->dcompDev) return false;
    if (FAILED(g->dcompDev->CreateTargetForHwnd(canvasHwnd_, TRUE, &g->dcompTarget)) || !g->dcompTarget) return false;
    if (FAILED(g->dcompDev->CreateVisual(&g->dcompVisual)) || !g->dcompVisual) return false;
    if (FAILED(g->dcompVisual->SetContent(g->swapChain.Get()))) return false;
    if (FAILED(g->dcompTarget->SetRoot(g->dcompVisual.Get()))) return false;
    if (FAILED(g->dcompDev->Commit())) return false;

    g->width = w;
    g->height = h;
    // 切换设备前务必先清理依赖旧 RenderTarget 的位图/画刷
    desktopSnapBrush_.Reset();
    desktopSnapBmp_.Reset();
    gpu_ = std::move(g);
    return true;
}

ID2D1RenderTarget* PresenterSession::activeCanvasRt() const {
    if (useGpuCanvas_ && gpu_ && gpu_->d2dCtx) {
        return gpu_->d2dCtx.Get();
    }
    return dcRt_.Get();
}

void PresenterSession::setCanvasHiddenForCapture(bool hidden) {
    if (!canvasHwnd_ || board_ != BoardMode::Transparent) return;
    if (useGpuCanvas_ && gpu_ && gpu_->dcompVisual && gpu_->dcompDev) {
        gpu_->dcompVisual->SetContent(hidden ? nullptr : gpu_->swapChain.Get());
        gpu_->dcompDev->Commit();
        if (hidden) DwmFlush();
    } else if (hidden) {
        BLENDFUNCTION hideBf{};
        hideBf.BlendOp = AC_SRC_OVER;
        hideBf.SourceConstantAlpha = 0;
        hideBf.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(canvasHwnd_, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &hideBf, ULW_ALPHA);
        DwmFlush();
    }
}

bool PresenterSession::ensureSurface() {
    if (!gfx().init()) return false;

    // 底部工具条始终用轻量的 uiRt_ 绘制
    if (!uiRt_) {
        D2D1_RENDER_TARGET_PROPERTIES uiProps = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.0f, 96.0f);
        if (FAILED(gfx().d2d->CreateDCRenderTarget(&uiProps, &uiRt_))) {
            releaseSurface();
            return false;
        }
        uiRt_->SetDpi(96.0f, 96.0f);
    }

    if (!roundStyle_) {
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &roundStyle_);
    }
    if (!dashStyle_) {
        D2D1_STROKE_STYLE_PROPERTIES dsp = D2D1::StrokeStyleProperties();
        dsp.dashStyle = D2D1_DASH_STYLE_DASH;
        gfx().d2d->CreateStrokeStyle(dsp, nullptr, 0, &dashStyle_);
    }

    // GPU DirectComposition 路径无需创建全屏 CPU DIB 与 dcRt_
    if (gpu_ && gpu_->d2dCtx) {
        return true;
    }

    if (dcRt_ && memDc_ && memBmp_) return true;
    int w = rectW(virtualBounds_);
    int h = rectH(virtualBounds_);
    if (w <= 0 || h <= 0) return false;

    HDC scr = GetDC(nullptr);
    memDc_ = CreateCompatibleDC(scr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    memBmp_ = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, scr);
    if (!memDc_ || !memBmp_) return false;
    oldBmp_ = SelectObject(memDc_, memBmp_);

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(gfx().d2d->CreateDCRenderTarget(&props, &dcRt_))) {
        releaseSurface();
        return false;
    }
    dcRt_->SetDpi(96.0f, 96.0f);
    return true;
}

void PresenterSession::releaseSurface() {
    // 严格先释放依赖 RenderTarget 的画刷和位图，再释放 RenderTarget 与 GPU 设备
    desktopSnapBrush_.Reset();
    desktopSnapBmp_.Reset();
    roundStyle_.Reset();
    dashStyle_.Reset();
    if (gpu_) {
        gpu_->release();
        gpu_.reset();
    }
    useGpuCanvas_ = false;
    uiRt_.Reset();
    dcRt_.Reset();
    if (memDc_) {
        if (oldBmp_) SelectObject(memDc_, oldBmp_);
        DeleteDC(memDc_);
        memDc_ = nullptr;
        oldBmp_ = nullptr;
    }
    if (memBmp_) {
        DeleteObject(memBmp_);
        memBmp_ = nullptr;
    }
}

void PresenterSession::applyClickThroughStyle() {
    if (!canvasHwnd_) return;
    LONG_PTR ex = GetWindowLongPtrW(canvasHwnd_, GWL_EXSTYLE);
    if (clickThrough_) {
        if (GetCapture() == canvasHwnd_) ReleaseCapture();
        // Windows 跨进程鼠标穿透要求同时具备 WS_EX_LAYERED | WS_EX_TRANSPARENT；
        // 对 WS_EX_NOREDIRECTIONBITMAP 窗口加 WS_EX_LAYERED 后补 SetLayeredWindowAttributes(255) 确保 DirectComposition 内容始终可见
        ex |= (WS_EX_LAYERED | WS_EX_TRANSPARENT);
        desktopSnapDirty_ = true; // 穿透期间桌面内容可能变化，切回画布再使用放大镜时自动刷新快照
    } else {
        if (useGpuCanvas_) {
            ex &= ~(WS_EX_TRANSPARENT | WS_EX_LAYERED);
        } else {
            ex &= ~WS_EX_TRANSPARENT;
        }
        if (desktopSnapDirty_) {
            bool hasMag = (tool_ == Tool::Magnifier);
            for (const auto& it : items_) {
                if (it.tool == Tool::Magnifier) { hasMag = true; break; }
            }
            if (hasMag) ensureDesktopSnap();
        }
    }
    SetWindowLongPtrW(canvasHwnd_, GWL_EXSTYLE, ex);
    if (clickThrough_ && useGpuCanvas_) {
        SetLayeredWindowAttributes(canvasHwnd_, 0, 255, LWA_ALPHA);
    }
    SetWindowPos(canvasHwnd_, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    layoutSubBar();
    if (subBarHwnd_) {
        ShowWindow(subBarHwnd_, clickThrough_ ? SW_HIDE : SW_SHOWNOACTIVATE);
    }
    dirty_ = true;
    renderCanvas();
    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
}

void PresenterSession::pushUndo() {
    if (undoStack_.size() >= 40) undoStack_.erase(undoStack_.begin());
    undoStack_.push_back(items_);
    redoStack_.clear();
}

bool PresenterSession::pickCustomColor(uint32_t initialRgb, uint32_t& outRgb) {
    // 选色框期间临时注销全局 Esc 热键，防止在选色框按 Esc 误退演示画布
    if (barHwnd_) {
        UnregisterHotKey(barHwnd_, kHkPresExit);
    }
    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = barHwnd_ ? barHwnd_ : canvasHwnd_;
    cc.lpCustColors = customColors_;
    cc.rgbResult = RGB((initialRgb >> 16) & 0xFF, (initialRgb >> 8) & 0xFF, initialRgb & 0xFF);
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;
    BOOL ok = ChooseColorW(&cc);
    if (barHwnd_ && active_) {
        RegisterHotKey(barHwnd_, kHkPresExit, 0, VK_ESCAPE);
        SetWindowPos(barHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (subBarHwnd_ && active_ && !clickThrough_) {
        SetWindowPos(subBarHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (outlineBarHwnd_ && active_ && IsWindowVisible(outlineBarHwnd_)) {
        SetWindowPos(outlineBarHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (textEditing_ && canvasHwnd_ && active_) {
        SetForegroundWindow(canvasHwnd_);
        SetFocus(canvasHwnd_);
    }
    if (!ok) return false;
    outRgb = (static_cast<uint32_t>(GetRValue(cc.rgbResult)) << 16) |
             (static_cast<uint32_t>(GetGValue(cc.rgbResult)) << 8) |
             static_cast<uint32_t>(GetBValue(cc.rgbResult));
    return true;
}

bool PresenterSession::pickFontFamily(const std::wstring& currentFamily, POINT screenPt, std::wstring& outFamily,
                                      const RECT* excludeScreenRect) {
    // 字体菜单/系统字体框期间临时注销全局 Esc 热键，防止误退演示画布
    if (barHwnd_) {
        UnregisterHotKey(barHwnd_, kHkPresExit);
    }
    HWND owner = canvasHwnd_ ? canvasHwnd_ : barHwnd_;
    bool ok = pickFontFamilyMenu(owner, screenPt, currentFamily, outFamily, excludeScreenRect);
    if (barHwnd_ && active_) {
        RegisterHotKey(barHwnd_, kHkPresExit, 0, VK_ESCAPE);
        SetWindowPos(barHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (subBarHwnd_ && active_ && !clickThrough_) {
        SetWindowPos(subBarHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (outlineBarHwnd_ && active_ && IsWindowVisible(outlineBarHwnd_)) {
        SetWindowPos(outlineBarHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (textEditing_ && canvasHwnd_ && active_) {
        SetForegroundWindow(canvasHwnd_);
        SetFocus(canvasHwnd_);
    }
    return ok;
}

void PresenterSession::buildMaskPatch(PresItem& item) {
    const int fullW = rectW(virtualBounds_);
    const int fullH = rectH(virtualBounds_);
    if (fullW <= 0 || fullH <= 0) return;

    const bool isBrush = !item.pts.empty();
    const int block = std::clamp(static_cast<int>(item.width * 2.0f + 4.0f), 6, 44);
    const int blurRadius = std::clamp(static_cast<int>(item.width * 1.4f + 3.0f), 4, 30);

    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (isBrush) {
        const float brushR = maskBrushDiameter(item.width) * dpi_ * 0.5f;
        const float pad = brushR + ((item.tool == Tool::Blur) ? static_cast<float>(blurRadius) : 2.0f) + 2.0f;
        float bx0 = item.pts[0].x, bx1 = bx0, by0 = item.pts[0].y, by1 = by0;
        for (const auto& p : item.pts) {
            bx0 = std::min(bx0, p.x); bx1 = std::max(bx1, p.x);
            by0 = std::min(by0, p.y); by1 = std::max(by1, p.y);
        }
        x0 = std::clamp(static_cast<int>(std::floor(bx0 - pad)), 0, fullW);
        y0 = std::clamp(static_cast<int>(std::floor(by0 - pad)), 0, fullH);
        x1 = std::clamp(static_cast<int>(std::ceil(bx1 + pad)), x0, fullW);
        y1 = std::clamp(static_cast<int>(std::ceil(by1 + pad)), y0, fullH);
    } else {
        x0 = std::clamp(static_cast<int>(std::floor(std::min(item.start.x, item.end.x))), 0, fullW);
        y0 = std::clamp(static_cast<int>(std::floor(std::min(item.start.y, item.end.y))), 0, fullH);
        x1 = std::clamp(static_cast<int>(std::ceil(std::max(item.start.x, item.end.x))), x0, fullW);
        y1 = std::clamp(static_cast<int>(std::ceil(std::max(item.start.y, item.end.y))), y0, fullH);
    }

    const int w = x1 - x0;
    const int h = y1 - y0;
    if (w < 2 || h < 2) {
        item.maskImg.reset();
        return;
    }

    // 优先直接复用整屏缓存 desktopSnap_（零窗口闪烁、拖动实时涂抹亚毫秒响应）
    if (board_ == BoardMode::Transparent) {
        if (desktopSnap_.width != fullW || desktopSnap_.height != fullH) {
            ensureDesktopSnap();
        }
    }

    item.maskOrigin = D2D1::Point2F(static_cast<float>(x0), static_cast<float>(y0));
    item.maskScaleX = 1.0f;
    item.maskScaleY = 1.0f;

    if (board_ == BoardMode::Transparent && desktopSnap_.width == fullW && desktopSnap_.height == fullH) {
        if (item.tool == Tool::Mosaic) {
            // 世界像素网格对齐，涂抹扩大包围盒时马赛克格子纹丝不动不抖动
            item.maskImg.width = w;
            item.maskImg.height = h;
            item.maskImg.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
            const int gy0 = (y0 / block) * block;
            const int gx0 = (x0 / block) * block;
            for (int gy = gy0; gy < y1; gy += block) {
                int gyEnd = std::min(fullH, gy + block);
                int dy0 = std::max(y0, gy);
                int dy1 = std::min(y1, gyEnd);
                for (int gx = gx0; gx < x1; gx += block) {
                    int gxEnd = std::min(fullW, gx + block);
                    int dx0 = std::max(x0, gx);
                    int dx1 = std::min(x1, gxEnd);
                    uint64_t sb = 0, sg = 0, sr = 0, cnt = 0;
                    for (int py = gy; py < gyEnd; ++py) {
                        const uint8_t* srcRow = desktopSnap_.pixels.data() + (static_cast<size_t>(py) * fullW + gx) * 4;
                        for (int px = 0; px < gxEnd - gx; ++px) {
                            sb += srcRow[px * 4 + 0];
                            sg += srcRow[px * 4 + 1];
                            sr += srcRow[px * 4 + 2];
                            ++cnt;
                        }
                    }
                    if (cnt == 0) continue;
                    uint8_t b = static_cast<uint8_t>(sb / cnt);
                    uint8_t g = static_cast<uint8_t>(sg / cnt);
                    uint8_t r = static_cast<uint8_t>(sr / cnt);
                    for (int py = dy0; py < dy1; ++py) {
                        uint8_t* dstRow = item.maskImg.pixels.data() + (static_cast<size_t>(py - y0) * w + (dx0 - x0)) * 4;
                        for (int px = 0; px < dx1 - dx0; ++px) {
                            dstRow[px * 4 + 0] = b;
                            dstRow[px * 4 + 1] = g;
                            dstRow[px * 4 + 2] = r;
                            dstRow[px * 4 + 3] = 255;
                        }
                    }
                }
            }
            return;
        }
        // 高斯模糊：从整屏缓存裁切；尺寸较大时 2x 降采样再模糊，速度提升 4 倍
        item.maskImg = cropImage(desktopSnap_, RECT{ x0, y0, x1, y1 });
        if (item.maskImg.empty()) return;
        if (item.maskImg.width >= 64 && item.maskImg.height >= 64) {
            ImageBuffer half;
            half.width = std::max(2, item.maskImg.width / 2);
            half.height = std::max(2, item.maskImg.height / 2);
            half.pixels.resize(static_cast<size_t>(half.width) * static_cast<size_t>(half.height) * 4);
            for (int y = 0; y < half.height; ++y) {
                int sy0 = std::min(item.maskImg.height - 1, y * 2);
                int sy1 = std::min(item.maskImg.height - 1, sy0 + 1);
                const uint8_t* r0 = item.maskImg.pixels.data() + static_cast<size_t>(sy0) * item.maskImg.width * 4;
                const uint8_t* r1 = item.maskImg.pixels.data() + static_cast<size_t>(sy1) * item.maskImg.width * 4;
                uint8_t* out = half.pixels.data() + static_cast<size_t>(y) * half.width * 4;
                for (int x = 0; x < half.width; ++x) {
                    int sx0 = std::min(item.maskImg.width - 1, x * 2) * 4;
                    int sx1 = std::min(item.maskImg.width - 1, x * 2 + 1) * 4;
                    out[x * 4 + 0] = static_cast<uint8_t>((r0[sx0 + 0] + r0[sx1 + 0] + r1[sx0 + 0] + r1[sx1 + 0]) >> 2);
                    out[x * 4 + 1] = static_cast<uint8_t>((r0[sx0 + 1] + r0[sx1 + 1] + r1[sx0 + 1] + r1[sx1 + 1]) >> 2);
                    out[x * 4 + 2] = static_cast<uint8_t>((r0[sx0 + 2] + r0[sx1 + 2] + r1[sx0 + 2] + r1[sx1 + 2]) >> 2);
                    out[x * 4 + 3] = 255;
                }
            }
            applyBoxBlurInPlace(half, std::max(2, blurRadius / 2));
            item.maskScaleX = static_cast<float>(w) / static_cast<float>(half.width);
            item.maskScaleY = static_cast<float>(h) / static_cast<float>(half.height);
            item.maskImg = std::move(half);
        } else {
            applyBoxBlurInPlace(item.maskImg, blurRadius);
        }
        return;
    }

    // 白板/黑板或抓屏缓存不可用时的 GDI 兜底路径
    setCanvasHiddenForCapture(true);
    HDC scr = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(scr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dc && bmp && bits) {
        HGDIOBJ old = SelectObject(dc, bmp);
        int sx = virtualBounds_.left + x0;
        int sy = virtualBounds_.top + y0;
        if (!BitBlt(dc, 0, 0, w, h, scr, sx, sy, SRCCOPY | CAPTUREBLT)) {
            BitBlt(dc, 0, 0, w, h, scr, sx, sy, SRCCOPY);
        }
        item.maskImg.width = w;
        item.maskImg.height = h;
        item.maskImg.pixels.resize(static_cast<size_t>(w) * h * 4);
        std::memcpy(item.maskImg.pixels.data(), bits, item.maskImg.pixels.size());
        SelectObject(dc, old);
    }
    if (bmp) DeleteObject(bmp);
    if (dc) DeleteDC(dc);
    ReleaseDC(nullptr, scr);
    setCanvasHiddenForCapture(false);

    if (item.maskImg.empty()) return;
    if (item.tool == Tool::Mosaic) {
        applyMosaicInPlace(item.maskImg, block);
    } else if (item.tool == Tool::Blur) {
        applyBoxBlurInPlace(item.maskImg, blurRadius);
    }
}

void PresenterSession::ensureDesktopSnap() {
    if (!ensureSurface()) return;
    int w = rectW(virtualBounds_);
    int h = rectH(virtualBounds_);
    if (w <= 0 || h <= 0) return;

    if (desktopSnapDirty_ || desktopSnap_.width != w || desktopSnap_.height != h) {
        setCanvasHiddenForCapture(true);
        RECT capBounds{};
        ImageBuffer freshImg;
        bool got = captureVirtualScreen(capBounds, freshImg, true);
        setCanvasHiddenForCapture(false);
        if (got && freshImg.width == w && freshImg.height == h) {
            desktopSnap_ = std::move(freshImg);
            desktopSnapBrush_.Reset();
            desktopSnapBmp_.Reset();
            desktopSnapDirty_ = false;
        } else if (got && !freshImg.empty()) {
            // 极端情况虚拟桌面刚改变尺寸，仍安全保存不崩溃
            desktopSnap_ = std::move(freshImg);
            desktopSnapBrush_.Reset();
            desktopSnapBmp_.Reset();
            desktopSnapDirty_ = false;
        }
    }

    ID2D1RenderTarget* rt = activeCanvasRt();
    if (!rt) return;
    if (!desktopSnapBmp_ && !desktopSnap_.empty()) {
        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        rt->CreateBitmap(D2D1::SizeU(desktopSnap_.width, desktopSnap_.height),
                         desktopSnap_.pixels.data(), static_cast<UINT32>(desktopSnap_.stride()),
                         bp, &desktopSnapBmp_);
    }
    if (!desktopSnapBrush_ && desktopSnapBmp_) {
        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
            D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        rt->CreateBitmapBrush(desktopSnapBmp_.Get(), bbp, &desktopSnapBrush_);
    }
}

int PresenterSession::nextStepNumber() const {
    int maxN = 0;
    for (const auto& it : items_) {
        if (it.tool == Tool::Step) maxN = std::max(maxN, it.stepNumber);
    }
    return maxN + 1;
}

D2D1_RECT_F PresenterSession::boundsOfItem(const PresItem& it) const {
    switch (it.tool) {
    case Tool::Rect:
    case Tool::Ellipse:
    case Tool::Line:
    case Tool::Arrow:
    case Tool::Mosaic:
    case Tool::Blur:
        if (!it.pts.empty()) {
            float rad = maskBrushDiameter(it.width) * dpi_ * 0.5f;
            float x0 = it.pts[0].x, x1 = x0, y0 = it.pts[0].y, y1 = y0;
            for (const auto& p : it.pts) {
                x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
                y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
            }
            return D2D1::RectF(x0 - rad, y0 - rad, x1 + rad, y1 + rad);
        }
        return D2D1::RectF(std::min(it.start.x, it.end.x), std::min(it.start.y, it.end.y),
                           std::max(it.start.x, it.end.x), std::max(it.start.y, it.end.y));
    case Tool::Magnifier: {
        float cx = (it.start.x + it.end.x) * 0.5f;
        float cy = (it.start.y + it.end.y) * 0.5f;
        float r = std::max(18.0f * dpi_, std::max(std::abs(it.end.x - it.start.x), std::abs(it.end.y - it.start.y)) * 0.5f);
        return D2D1::RectF(cx - r, cy - r, cx + r, cy + r);
    }
    case Tool::Pen:
    case Tool::Highlighter: {
        if (it.pts.empty()) return D2D1::RectF(it.start.x, it.start.y, it.end.x, it.end.y);
        float x0 = it.pts[0].x, x1 = x0, y0 = it.pts[0].y, y1 = y0;
        for (const auto& p : it.pts) {
            x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
            y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
        }
        return D2D1::RectF(x0, y0, x1, y1);
    }
    case Tool::Step: {
        float r = std::clamp((11.0f + it.width * 1.15f) * dpi_, 12.0f * dpi_, 34.0f * dpi_);
        return D2D1::RectF(it.start.x - r, it.start.y - r, it.start.x + r, it.start.y + r);
    }
    case Tool::Text: {
        float fs = it.fontSize * dpi_;
        float w = 24.0f * dpi_, h = fs * 1.2f;
        if (!it.text.empty()) {
            if (auto layout = AnnotationDocument::createTextLayout(it.text, fs, it.bold, it.italic, it.fontFamily)) {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                w = std::max(w, tm.widthIncludingTrailingWhitespace);
                h = std::max(h, tm.height);
            }
        }
        return D2D1::RectF(it.start.x, it.start.y, it.start.x + w, it.start.y + h);
    }
    default:
        return D2D1::RectF(0, 0, 0, 0);
    }
}

int PresenterSession::hitTestItem(POINT localPt) const {
    D2D1_POINT_2F pt{ static_cast<float>(localPt.x), static_cast<float>(localPt.y) };
    const float baseTol = 10.0f * dpi_;
    for (int i = static_cast<int>(items_.size()) - 1; i >= 0; --i) {
        const auto& it = items_[i];
        const float tol = std::max(baseTol, it.width * dpi_ + 6.0f * dpi_);
        switch (it.tool) {
        case Tool::Rect: {
            auto r = boundsOfItem(it);
            bool inOuter = pt.x >= r.left - tol && pt.x <= r.right + tol &&
                           pt.y >= r.top - tol && pt.y <= r.bottom + tol;
            bool inInner = pt.x >= r.left + tol && pt.x <= r.right - tol &&
                           pt.y >= r.top + tol && pt.y <= r.bottom - tol;
            if (inOuter && !inInner) return i;
            break;
        }
        case Tool::Ellipse: {
            auto r = boundsOfItem(it);
            float cx = (r.left + r.right) * 0.5f;
            float cy = (r.top + r.bottom) * 0.5f;
            float rx = std::max(1.0f, (r.right - r.left) * 0.5f);
            float ry = std::max(1.0f, (r.bottom - r.top) * 0.5f);
            float norm = std::hypot((pt.x - cx) / rx, (pt.y - cy) / ry);
            float tolNorm = tol / std::min(rx, ry);
            if (std::abs(norm - 1.0f) <= std::max(0.18f, tolNorm)) return i;
            break;
        }
        case Tool::Line:
        case Tool::Arrow:
            if (distPointToSegment2D(pt, it.start, it.end) <= std::max(tol, it.width * dpi_ * 2.0f)) return i;
            break;
        case Tool::Pen:
        case Tool::Highlighter: {
            float ptol = (it.tool == Tool::Highlighter) ? std::max(12.0f * dpi_, it.width * dpi_ * 2.5f) : tol;
            for (size_t k = 1; k < it.pts.size(); ++k) {
                if (distPointToSegment2D(pt, it.pts[k - 1], it.pts[k]) <= ptol) return i;
            }
            break;
        }
        case Tool::Magnifier: {
            float cx = (it.start.x + it.end.x) * 0.5f;
            float cy = (it.start.y + it.end.y) * 0.5f;
            float r = std::max(18.0f * dpi_, std::max(std::abs(it.end.x - it.start.x), std::abs(it.end.y - it.start.y)) * 0.5f);
            if (std::hypot(pt.x - cx, pt.y - cy) <= r + 4.0f * dpi_) return i;
            break;
        }
        case Tool::Mosaic:
        case Tool::Blur: {
            if (!it.pts.empty()) {
                float ptol = maskBrushDiameter(it.width) * dpi_ * 0.5f + 4.0f * dpi_;
                if (it.pts.size() == 1) {
                    if (std::hypot(pt.x - it.pts[0].x, pt.y - it.pts[0].y) <= ptol) return i;
                } else {
                    for (size_t k = 1; k < it.pts.size(); ++k) {
                        if (distPointToSegment2D(pt, it.pts[k - 1], it.pts[k]) <= ptol) return i;
                    }
                }
                break;
            }
            auto r = boundsOfItem(it);
            float pad = 4.0f * dpi_;
            if (pt.x >= r.left - pad && pt.x <= r.right + pad && pt.y >= r.top - pad && pt.y <= r.bottom + pad) {
                return i;
            }
            break;
        }
        case Tool::Step:
        case Tool::Text: {
            auto r = boundsOfItem(it);
            float pad = 4.0f * dpi_;
            if (pt.x >= r.left - pad && pt.x <= r.right + pad && pt.y >= r.top - pad && pt.y <= r.bottom + pad) {
                return i;
            }
            break;
        }
        default:
            break;
        }
    }
    return -1;
}

void PresenterSession::moveItem(int idx, float dx, float dy) {
    if (idx < 0 || idx >= static_cast<int>(items_.size())) return;
    auto& it = items_[idx];
    it.start.x += dx; it.start.y += dy;
    it.end.x += dx;   it.end.y += dy;
    it.maskOrigin.x += dx;
    it.maskOrigin.y += dy;
    for (auto& p : it.pts) {
        p.x += dx;
        p.y += dy;
    }
}

void PresenterSession::deleteSelectedItem() {
    if (selectedItem_ < 0 || selectedItem_ >= static_cast<int>(items_.size())) return;
    pushUndo();
    items_.erase(items_.begin() + selectedItem_);
    selectedItem_ = -1;
    hoverItem_ = -1;
    layoutSubBar();
    dirty_ = true;
    renderCanvas();
    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
}

int PresenterSession::hitTextItem(POINT localPt) const {
    for (int i = static_cast<int>(items_.size()) - 1; i >= 0; --i) {
        const auto& it = items_[i];
        if (it.tool != Tool::Text || it.text.empty()) continue;
        auto layout = AnnotationDocument::createTextLayout(it.text, it.fontSize * dpi_, it.bold, it.italic, it.fontFamily);
        if (!layout) continue;
        DWRITE_TEXT_METRICS tm{};
        layout->GetMetrics(&tm);
        float pad = 6.0f * dpi_;
        float x0 = it.start.x - pad;
        float y0 = it.start.y - pad;
        float x1 = it.start.x + std::max(tm.widthIncludingTrailingWhitespace, 20.0f * dpi_) + pad;
        float y1 = it.start.y + std::max(tm.height, it.fontSize * dpi_) + pad;
        if (localPt.x >= x0 && localPt.x <= x1 && localPt.y >= y0 && localPt.y <= y1) {
            return i;
        }
    }
    return -1;
}

void PresenterSession::measureActiveTextBounds(D2D1_RECT_F& outTextRc, D2D1_RECT_F& outOuterRc) const {
    float fs = activeFontSize_ * dpi_;
    float minW = 12.0f * dpi_;
    float minH = std::max(16.0f * dpi_, fs * 1.32f);
    float w = minW, h = minH;
    if (!textBuf_.empty()) {
        if (auto layout = AnnotationDocument::createTextLayout(textBuf_, fs, activeBold_, activeItalic_, activeFontFamily_)) {
            DWRITE_TEXT_METRICS tm{};
            layout->GetMetrics(&tm);
            w = std::max(minW, tm.widthIncludingTrailingWhitespace);
            h = std::max(minH, tm.height);
        }
    }
    outTextRc = D2D1::RectF(textPos_.x, textPos_.y, textPos_.x + w, textPos_.y + h);
    outOuterRc = D2D1::RectF(outTextRc.left - 6.0f * dpi_, outTextRc.top - 4.0f * dpi_,
                             outTextRc.right + 8.0f * dpi_, outTextRc.bottom + 4.0f * dpi_);
}

size_t PresenterSession::hitTestActiveTextPos(POINT localPt) const {
    if (textBuf_.empty()) return 0;
    if (auto layout = AnnotationDocument::createTextLayout(textBuf_, activeFontSize_ * dpi_, activeBold_, activeItalic_, activeFontFamily_)) {
        BOOL isTrail = FALSE, isInside = FALSE;
        DWRITE_HIT_TEST_METRICS htm{};
        if (SUCCEEDED(layout->HitTestPoint(static_cast<float>(localPt.x) - textPos_.x,
                                           static_cast<float>(localPt.y) - textPos_.y,
                                           &isTrail, &isInside, &htm))) {
            size_t pos = htm.textPosition + (isTrail ? htm.length : 0);
            return std::min(pos, textBuf_.size());
        }
    }
    return textBuf_.size();
}

D2D1_RECT_F PresenterSession::activeTextEditRect() const {
    D2D1_RECT_F tb{}, outer{};
    measureActiveTextBounds(tb, outer);
    return outer;
}

void PresenterSession::updateImePos() {
    if (!textEditing_ || !canvasHwnd_) return;
    HIMC himc = ImmGetContext(canvasHwnd_);
    if (!himc) return;
    float cx = textPos_.x;
    float cy = textPos_.y + activeFontSize_ * dpi_;
    if (auto layout = AnnotationDocument::createTextLayout(textBuf_.empty() ? L" " : textBuf_,
                                                           activeFontSize_ * dpi_, activeBold_, activeItalic_, activeFontFamily_)) {
        float pxCaret = 0.0f, pyCaret = 0.0f;
        DWRITE_HIT_TEST_METRICS htm{};
        UINT32 pos = static_cast<UINT32>(std::min(textCaret_, textBuf_.size()));
        if (SUCCEEDED(layout->HitTestTextPosition(pos, FALSE, &pxCaret, &pyCaret, &htm))) {
            cx = textPos_.x + pxCaret;
            cy = textPos_.y + pyCaret + htm.height;
        }
    }
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos = POINT{ static_cast<LONG>(cx), static_cast<LONG>(cy) };
    ImmSetCompositionWindow(himc, &cf);
    LOGFONTW lf{};
    lf.lfHeight = -static_cast<LONG>(std::lround(activeFontSize_ * dpi_));
    lf.lfWeight = activeBold_ ? FW_BOLD : FW_NORMAL;
    lf.lfItalic = activeItalic_ ? TRUE : FALSE;
    lf.lfCharSet = DEFAULT_CHARSET;
    lstrcpynW(lf.lfFaceName, activeFontFamily_.empty() ? L"Microsoft YaHei UI" : activeFontFamily_.c_str(), LF_FACESIZE);
    ImmSetCompositionFontW(himc, &lf);
    ImmReleaseContext(canvasHwnd_, himc);
}

void PresenterSession::beginTextEdit(POINT localPt, int editIdx) {
    if (textEditing_) commitTextEdit(true);
    textEditing_ = true;
    textEditIdx_ = editIdx;
    textSelecting_ = false;
    textDraggingBox_ = false;
    textResizingBox_ = false;
    textBlinkBase_ = GetTickCount64();

    if (editIdx >= 0 && editIdx < static_cast<int>(items_.size()) && items_[editIdx].tool == Tool::Text) {
        const auto& it = items_[editIdx];
        textPos_ = it.start;
        textBuf_ = it.text;
        activeColor_ = it.colorRgb;
        activeFontSize_ = it.fontSize;
        activeFontFamily_ = it.fontFamily.empty() ? L"Microsoft YaHei UI" : it.fontFamily;
        activeBold_ = it.bold;
        activeItalic_ = it.italic;
        activeOutline_ = it.outline;
        activeOutlineColor_ = it.outlineColorRgb;
        activeOutlineWidth_ = it.outlineWidth;
    } else {
        textEditIdx_ = -1;
        textPos_ = D2D1::Point2F(static_cast<float>(localPt.x), static_cast<float>(localPt.y) - activeFontSize_ * dpi_ * 0.45f);
        textBuf_.clear();
    }
    textCaret_ = textAnchor_ = textBuf_.size();
    if (canvasHwnd_) {
        SetForegroundWindow(canvasHwnd_);
        SetFocus(canvasHwnd_);
    }
    layoutSubBar();
    updateImePos();
    dirty_ = true;
    renderCanvas();
}

void PresenterSession::commitTextEdit(bool save) {
    if (!textEditing_) return;
    bool hasNonSpace = false;
    for (wchar_t ch : textBuf_) {
        if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') { hasNonSpace = true; break; }
    }
    int landedIdx = -1;
    if (save && hasNonSpace) {
        pushUndo();
        PresItem it;
        it.tool = Tool::Text;
        it.colorRgb = activeColor_;
        it.start = textPos_;
        it.end = textPos_;
        it.text = textBuf_;
        it.fontFamily = activeFontFamily_;
        it.fontSize = activeFontSize_;
        it.bold = activeBold_;
        it.italic = activeItalic_;
        it.outline = activeOutline_;
        it.outlineColorRgb = activeOutlineColor_;
        it.outlineWidth = activeOutlineWidth_;
        if (textEditIdx_ >= 0 && textEditIdx_ < static_cast<int>(items_.size())) {
            items_[textEditIdx_] = std::move(it);
            landedIdx = textEditIdx_;
        } else {
            items_.push_back(std::move(it));
            landedIdx = static_cast<int>(items_.size()) - 1;
        }
    } else if (save && !hasNonSpace && textEditIdx_ >= 0 && textEditIdx_ < static_cast<int>(items_.size())) {
        // 清空已有文字即删除该图元
        pushUndo();
        items_.erase(items_.begin() + textEditIdx_);
    }

    textEditing_ = false;
    textEditIdx_ = -1;
    textBuf_.clear();
    textCaret_ = textAnchor_ = 0;
    textSelecting_ = false;
    textDraggingBox_ = false;
    textResizingBox_ = false;
    selectedItem_ = landedIdx;
    layoutSubBar();
    dirty_ = true;
    renderCanvas();
    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
}

bool PresenterSession::deleteActiveTextSelection() {
    size_t a = std::min(textAnchor_, textCaret_);
    size_t b = std::max(textAnchor_, textCaret_);
    if (b > a && b <= textBuf_.size()) {
        textBuf_.erase(a, b - a);
        textCaret_ = textAnchor_ = a;
        return true;
    }
    return false;
}

void PresenterSession::insertActiveText(const std::wstring& s) {
    if (s.empty()) return;
    deleteActiveTextSelection();
    size_t pos = std::min(textCaret_, textBuf_.size());
    textBuf_.insert(pos, s);
    textCaret_ = textAnchor_ = pos + s.size();
    textBlinkBase_ = GetTickCount64();
}

void PresenterSession::layoutSubBar() {
    subBtns_.clear();
    subSliderTrack_ = {};
    subSliderHit_ = {};
    if (!subBarHwnd_ || !barHwnd_) return;

    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    const Tool effTool = hasSel ? items_[selectedItem_].tool : tool_;
    const bool inShape = (effTool == Tool::Rect || effTool == Tool::Ellipse || effTool == Tool::Line || effTool == Tool::Arrow);
    const bool inBrush = (effTool == Tool::Pen || effTool == Tool::Highlighter);
    const bool inMask  = (effTool == Tool::Mosaic || effTool == Tool::Blur);
    const bool inText  = (effTool == Tool::Text || textEditing_);
    const bool inSpot  = (!hasSel && !textEditing_ && tool_ == Tool::Spotlight);
    const bool needColor = !inMask && !inSpot;

    const int padX = px(10.0f);
    const int itemS = px(24.0f);
    const int gap = px(4.0f);
    const int groupGap = px(10.0f);
    const int iy = (subBarH_ - itemS) / 2;
    int x = padX;

    if (inShape) {
        subBtns_.push_back(SubBtn{ SubBtnId::ToolRect,    RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolRect),    0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolEllipse, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolEllipse), 0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolLine,    RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolLine),    0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolArrow,   RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolArrow),   0 }); x += itemS;
    } else if (inBrush) {
        subBtns_.push_back(SubBtn{ SubBtnId::ToolPen,         RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolPen),         0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolHighlighter, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolHighlighter), 0 }); x += itemS;
    } else if (inMask) {
        subBtns_.push_back(SubBtn{ SubBtnId::ToolMosaic, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolMosaic),    0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolBlur,   RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolBlur),      0 }); x += itemS + groupGap - px(2.0f);
        subBtns_.push_back(SubBtn{ SubBtnId::MaskBrush,  RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolMaskBrush), 0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::MaskRect,   RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolMaskRect),  0 }); x += itemS;
    } else if (inText) {
        const int fontBtnW = px(88.0f);
        subBtns_.push_back(SubBtn{ SubBtnId::TextFont,    RECT{ x, iy, x + fontBtnW, iy + itemS }, tr(StrId::ToolSelectFont),    0 }); x += fontBtnW + gap + px(2.0f);
        subBtns_.push_back(SubBtn{ SubBtnId::TextBold,    RECT{ x, iy, x + itemS, iy + itemS },    tr(StrId::ToolBold),          0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::TextItalic,  RECT{ x, iy, x + itemS, iy + itemS },    tr(StrId::ToolItalic),        0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::TextOutline, RECT{ x, iy, x + itemS, iy + itemS },    tr(StrId::ToolOutlineToggle), 0 }); x += itemS;
    }

    if (needColor) {
        if (!subBtns_.empty()) x += groupGap;
        const SubBtnId cIds[7] = {
            SubBtnId::Color0, SubBtnId::Color1, SubBtnId::Color2, SubBtnId::Color3,
            SubBtnId::Color4, SubBtnId::Color5, SubBtnId::Color6
        };
        const StrId cTipIds[7] = {
            StrId::ColRed, StrId::ColOrange, StrId::ColGreen, StrId::ColBlue,
            StrId::ColPurple, StrId::ColWhite, StrId::ColBlack
        };
        for (int i = 0; i < 7; ++i) {
            subBtns_.push_back(SubBtn{ cIds[i], RECT{ x, iy, x + itemS, iy + itemS }, tr(cTipIds[i]), kPalette[i] });
            x += itemS + gap;
        }
        subBtns_.push_back(SubBtn{ SubBtnId::CustomColor, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolCustomColor), 0 });
        x += itemS;
    }

    if (inSpot) {
        x += px(36.0f); // 左侧“光圈”文字标签
    } else if (!subBtns_.empty()) {
        x += groupGap + px(4.0f);
    }

    const int sliderW = px(112.0f);
    const int midY = subBarH_ / 2;
    const int halfH = std::max(2, px(2.2f));
    subSliderTrack_ = RECT{ x, midY - halfH, x + sliderW, midY + halfH };
    subSliderHit_   = RECT{ x - px(8.0f), 0, x + sliderW + px(8.0f), subBarH_ };
    x += sliderW + px(8.0f) + px(32.0f) + padX;

    subBarW_ = x;
    RECT barRc{};
    GetWindowRect(barHwnd_, &barRc);
    int sx = (barRc.left + barRc.right - subBarW_) / 2;
    sx = std::clamp<int>(sx, primaryMon_.left + 8, std::max<int>(primaryMon_.left + 8, primaryMon_.right - subBarW_ - 8));
    int sy = barRc.top - subBarH_ - px(6.0f);
    SetWindowPos(subBarHwnd_, HWND_TOPMOST, sx, sy, subBarW_, subBarH_, SWP_NOACTIVATE);
    InvalidateRect(subBarHwnd_, nullptr, FALSE);
    layoutOutlineBar();
}

void PresenterSession::layoutOutlineBar() {
    outlineBtns_.clear();
    outlineSliderTrack_ = {};
    outlineSliderHit_ = {};
    if (!outlineBarHwnd_ || !subBarHwnd_) return;

    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    const bool selIsText = hasSel && items_[selectedItem_].tool == Tool::Text;
    const bool showTextProps = (tool_ == Tool::Text || textEditing_ || selIsText);
    const bool curOutline = textEditing_ ? activeOutline_ : (selIsText ? items_[selectedItem_].outline : activeOutline_);

    if (clickThrough_ || !showTextProps || !curOutline) {
        ShowWindow(outlineBarHwnd_, SW_HIDE);
        return;
    }

    const int padX = px(10.0f);
    const int itemS = px(24.0f);
    const int gap = px(4.0f);
    const int iy = (outlineBarH_ - itemS) / 2;
    int x = padX + px(34.0f); // 左侧“描边”文字标签

    const SubBtnId oIds[7] = {
        SubBtnId::OutlineColor0, SubBtnId::OutlineColor1, SubBtnId::OutlineColor2, SubBtnId::OutlineColor3,
        SubBtnId::OutlineColor4, SubBtnId::OutlineColor5, SubBtnId::OutlineColor6
    };
    const StrId oTipIds[7] = {
        StrId::OColWhite, StrId::OColBlack, StrId::OColRed, StrId::OColOrange,
        StrId::OColGreen, StrId::OColBlue, StrId::OColPurple
    };
    for (int i = 0; i < 7; ++i) {
        outlineBtns_.push_back(SubBtn{ oIds[i], RECT{ x, iy, x + itemS, iy + itemS }, tr(oTipIds[i]), kOutlinePalette[i] });
        x += itemS + gap;
    }
    outlineBtns_.push_back(SubBtn{ SubBtnId::OutlineCustomColor, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolOutlineCustomColor), 0 });
    x += itemS + px(12.0f);

    const int sliderW = px(100.0f);
    const int midY = outlineBarH_ / 2;
    const int halfH = std::max(2, px(2.2f));
    outlineSliderTrack_ = RECT{ x, midY - halfH, x + sliderW, midY + halfH };
    outlineSliderHit_   = RECT{ x - px(8.0f), 0, x + sliderW + px(8.0f), outlineBarH_ };
    x += sliderW + px(8.0f) + px(28.0f) + padX;

    outlineBarW_ = x;
    RECT subRc{};
    GetWindowRect(subBarHwnd_, &subRc);
    int ox = (subRc.left + subRc.right - outlineBarW_) / 2;
    ox = std::clamp<int>(ox, primaryMon_.left + 8, std::max<int>(primaryMon_.left + 8, primaryMon_.right - outlineBarW_ - 8));
    int oy = subRc.top - outlineBarH_ - px(6.0f);
    SetWindowPos(outlineBarHwnd_, HWND_TOPMOST, ox, oy, outlineBarW_, outlineBarH_, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
}

void PresenterSession::applySubSliderFromX(int x) {
    int span = rectW(subSliderTrack_);
    if (span <= 1) return;
    float t = std::clamp(static_cast<float>(x - subSliderTrack_.left) / static_cast<float>(span), 0.0f, 1.0f);
    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    const bool selIsText = hasSel && items_[selectedItem_].tool == Tool::Text;
    const bool isFont = (textEditing_ || selIsText || (!hasSel && tool_ == Tool::Text));

    const bool selIsMag  = hasSel && items_[selectedItem_].tool == Tool::Magnifier;
    const bool isZoom    = (selIsMag || (!hasSel && !textEditing_ && tool_ == Tool::Magnifier));

    if (!hasSel && !textEditing_ && tool_ == Tool::Spotlight) {
        spotlightRadius_ = std::round(70.0f + t * (380.0f - 70.0f));
    } else if (!hasSel && !textEditing_ && tool_ == Tool::Laser) {
        laserWidth_ = std::round(2.0f + t * (16.0f - 2.0f));
    } else if (isZoom) {
        float z = std::clamp(std::round((1.5f + t * (4.0f - 1.5f)) * 10.0f) * 0.1f, 1.5f, 4.0f);
        activeZoom_ = z;
        if (selIsMag) {
            if (!sliderUndoPushed_) { pushUndo(); sliderUndoPushed_ = true; }
            items_[selectedItem_].zoom = z;
        }
    } else if (isFont) {
        float fs = std::round(12.0f + t * (120.0f - 12.0f));
        activeFontSize_ = fs;
        if (selIsText) {
            if (!sliderUndoPushed_) { pushUndo(); sliderUndoPushed_ = true; }
            items_[selectedItem_].fontSize = fs;
        }
        if (textEditing_) updateImePos();
    } else {
        float sw = std::round(1.0f + t * (20.0f - 1.0f));
        activeStrokeW_ = sw;
        if (hasSel) {
            if (!sliderUndoPushed_) { pushUndo(); sliderUndoPushed_ = true; }
            items_[selectedItem_].width = sw;
        }
    }
    dirty_ = true;
    renderCanvas();
    if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
}

void PresenterSession::applyOutlineSliderFromX(int x) {
    int span = rectW(outlineSliderTrack_);
    if (span <= 1) return;
    float t = std::clamp(static_cast<float>(x - outlineSliderTrack_.left) / static_cast<float>(span), 0.0f, 1.0f);
    float ow = std::round(1.0f + t * (12.0f - 1.0f));
    activeOutlineWidth_ = ow;
    if (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
        items_[selectedItem_].tool == Tool::Text) {
        if (!sliderUndoPushed_) { pushUndo(); sliderUndoPushed_ = true; }
        items_[selectedItem_].outlineWidth = ow;
    }
    dirty_ = true;
    renderCanvas();
    if (outlineBarHwnd_) InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
}

void PresenterSession::renderCanvas() {
    if (!active_ || !canvasHwnd_ || !ensureSurface()) return;
    ID2D1RenderTarget* rt = activeCanvasRt();
    if (!rt) return;

    const int W = rectW(virtualBounds_);
    const int H = rectH(virtualBounds_);
    if (!useGpuCanvas_) {
        RECT rc{ 0, 0, W, H };
        if (FAILED(dcRt_->BindDC(memDc_, &rc))) return;
    }

    const ULONGLONG now = GetTickCount64();

    rt->BeginDraw();
    if (board_ == BoardMode::White) {
        rt->Clear(D2D1::ColorF(0xF8FAFC, 1.0f));
    } else if (board_ == BoardMode::Black) {
        rt->Clear(D2D1::ColorF(0x0F172A, 1.0f));
    } else if (!clickThrough_ && !useGpuCanvas_) {
        // 软件分层窗口需 1/255 透明底拦截鼠标；GPU DirectComposition 窗口零 alpha 即可原生命中
        rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f / 255.0f));
    } else {
        rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    }

    // 绘制全部持久图元（矩形 / 椭圆 / 箭头 / 画笔 / 荧光笔 / 马赛克 / 高斯模糊 / 放大镜）
    ID2D1StrokeStyle* roundStyle = roundStyle_.Get();
    ID2D1StrokeStyle* dashStyle  = dashStyle_.Get();

    auto drawOneItem = [&](const PresItem& it, bool isDraft) {
        const float sw = it.width * dpi_;
        auto normR = D2D1::RectF(std::min(it.start.x, it.end.x), std::min(it.start.y, it.end.y),
                                 std::max(it.start.x, it.end.x), std::max(it.start.y, it.end.y));
        if (it.tool == Tool::Mosaic || it.tool == Tool::Blur) {
            if (!it.maskImg.empty()) {
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
                ComPtr<ID2D1Bitmap> bmp;
                if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(it.maskImg.width, it.maskImg.height),
                                               it.maskImg.pixels.data(), static_cast<UINT32>(it.maskImg.stride()),
                                               bp, &bmp))) {
                    if (!it.pts.empty()) {
                        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
                            D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                        ComPtr<ID2D1BitmapBrush> mBr;
                        if (SUCCEEDED(rt->CreateBitmapBrush(bmp.Get(), bbp, &mBr))) {
                            mBr->SetTransform(D2D1::Matrix3x2F::Scale(it.maskScaleX, it.maskScaleY) *
                                              D2D1::Matrix3x2F::Translation(it.maskOrigin.x, it.maskOrigin.y));
                            const float brushDiam = maskBrushDiameter(it.width) * dpi_;
                            if (it.pts.size() == 1) {
                                float r = brushDiam * 0.5f;
                                rt->FillEllipse(D2D1::Ellipse(it.pts[0], r, r), mBr.Get());
                            } else {
                                ComPtr<ID2D1PathGeometry> geo;
                                ComPtr<ID2D1GeometrySink> sink;
                                if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
                                    sink->BeginFigure(it.pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
                                    for (size_t k = 1; k < it.pts.size(); ++k) sink->AddLine(it.pts[k]);
                                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                                    sink->Close();
                                    rt->DrawGeometry(geo.Get(), mBr.Get(), brushDiam, roundStyle);
                                }
                            }
                        }
                    } else {
                        rt->DrawBitmap(bmp.Get(), normR, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    }
                }
            } else if (isDraft && it.pts.empty()) {
                ComPtr<ID2D1SolidColorBrush> fillBr, rimBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.35f), &fillBr)) &&
                    SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.95f), &rimBr))) {
                    rt->FillRectangle(normR, fillBr.Get());
                    rt->DrawRectangle(normR, rimBr.Get(), 1.5f * dpi_, dashStyle);
                }
            }
            return;
        }
        if (it.tool == Tool::Magnifier) {
            float cx = (it.start.x + it.end.x) * 0.5f;
            float cy = (it.start.y + it.end.y) * 0.5f;
            float r = std::max(18.0f * dpi_, std::max(std::abs(it.end.x - it.start.x), std::abs(it.end.y - it.start.y)) * 0.5f);
            float z = std::clamp(it.zoom, 1.5f, 4.0f);

            // 直接复用缓存整屏 BitmapBrush 做单次 FillEllipse 缩放填充（GPU 显存采样，零离屏层分配）
            ComPtr<ID2D1SolidColorBrush> shBr, bgBr, whiteBr, rimBr;
            if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f), &shBr))) {
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 3.0f * dpi_), r + 1.5f * dpi_, r + 1.5f * dpi_), shBr.Get());
            }
            if (board_ == BoardMode::Transparent && desktopSnapBrush_) {
                desktopSnapBrush_->SetTransform(D2D1::Matrix3x2F::Scale(z, z, D2D1::Point2F(cx, cy)));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), desktopSnapBrush_.Get());
            } else {
                D2D1_COLOR_F baseFill = (board_ == BoardMode::Black) ? D2D1::ColorF(0x0F172A, 1.0f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
                if (SUCCEEDED(rt->CreateSolidColorBrush(baseFill, &bgBr))) {
                    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), bgBr.Get());
                }
            }
            if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), &whiteBr))) {
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), std::max(1.0f, r - 1.5f * dpi_), std::max(1.0f, r - 1.5f * dpi_)),
                                whiteBr.Get(), 1.6f * dpi_);
            }
            if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(it.colorRgb, 1.0f), &rimBr))) {
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), rimBr.Get(), 2.8f * dpi_);
            }
            return;
        }

        float alpha = (it.tool == Tool::Highlighter) ? 0.36f : 0.96f;
        ComPtr<ID2D1SolidColorBrush> br;
        if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(it.colorRgb, alpha), &br))) return;

        if (it.tool == Tool::Rect) {
            rt->DrawRectangle(normR, br.Get(), sw);
        } else if (it.tool == Tool::Ellipse) {
            D2D1_ELLIPSE el = D2D1::Ellipse(
                D2D1::Point2F((normR.left + normR.right) * 0.5f, (normR.top + normR.bottom) * 0.5f),
                (normR.right - normR.left) * 0.5f, (normR.bottom - normR.top) * 0.5f);
            rt->DrawEllipse(el, br.Get(), sw);
        } else if (it.tool == Tool::Line) {
            rt->DrawLine(it.start, it.end, br.Get(), sw, roundStyle);
        } else if (it.tool == Tool::Arrow) {
            float dx = it.end.x - it.start.x;
            float dy = it.end.y - it.start.y;
            float len = std::hypot(dx, dy);
            if (len < 2.0f) return;
            float ux = dx / len, uy = dy / len;
            float pxv = -uy, pyv = ux;
            float headLen = std::clamp(sw * 5.2f + 8.0f * dpi_, 14.0f * dpi_, std::min(40.0f * dpi_, len * 0.65f));
            float headW = headLen * 0.42f;
            float tailW = sw * 0.55f;
            D2D1_POINT_2F base{ it.end.x - ux * headLen, it.end.y - uy * headLen };
            D2D1_POINT_2F neckL{ base.x + pxv * (sw * 0.85f), base.y + pyv * (sw * 0.85f) };
            D2D1_POINT_2F neckR{ base.x - pxv * (sw * 0.85f), base.y - pyv * (sw * 0.85f) };
            D2D1_POINT_2F wingL{ base.x + pxv * headW, base.y + pyv * headW };
            D2D1_POINT_2F wingR{ base.x - pxv * headW, base.y - pyv * headW };
            D2D1_POINT_2F tailL{ it.start.x + pxv * tailW, it.start.y + pyv * tailW };
            D2D1_POINT_2F tailR{ it.start.x - pxv * tailW, it.start.y - pyv * tailW };
            ComPtr<ID2D1PathGeometry> geo;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
                sink->BeginFigure(it.end, D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(wingL); sink->AddLine(neckL); sink->AddLine(tailL);
                sink->AddLine(tailR); sink->AddLine(neckR); sink->AddLine(wingR);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(geo.Get(), br.Get());
            }
        } else if (it.tool == Tool::Pen || it.tool == Tool::Highlighter) {
            if (it.pts.size() < 2) return;
            float bw = (it.tool == Tool::Highlighter) ? (sw * 3.0f) : sw;
            ComPtr<ID2D1PathGeometry> geo;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
                sink->BeginFigure(it.pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
                for (size_t i = 1; i < it.pts.size(); ++i) sink->AddLine(it.pts[i]);
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(geo.Get(), br.Get(), bw, roundStyle);
            }
        } else if (it.tool == Tool::Step) {
            float r = std::clamp((11.0f + it.width * 1.15f) * dpi_, 12.0f * dpi_, 34.0f * dpi_);
            ComPtr<ID2D1SolidColorBrush> whiteBr;
            if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                rt->FillEllipse(D2D1::Ellipse(it.start, r, r), br.Get());
                rt->DrawEllipse(D2D1::Ellipse(it.start, r, r), whiteBr.Get(), 2.0f * dpi_);
                std::wstring num = std::to_wstring(it.stepNumber);
                ComPtr<IDWriteTextFormat> sfmt;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                             r * 1.05f, L"en-US", &sfmt))) {
                    sfmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    sfmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    rt->DrawTextW(num.c_str(), static_cast<UINT32>(num.size()), sfmt.Get(),
                                  D2D1::RectF(it.start.x - r, it.start.y - r, it.start.x + r, it.start.y + r),
                                  whiteBr.Get());
                }
            }
        } else if (it.tool == Tool::Text) {
            if (it.text.empty()) return;
            if (auto layout = AnnotationDocument::createTextLayout(it.text, it.fontSize * dpi_, it.bold, it.italic, it.fontFamily)) {
                AnnotationDocument::drawStyledText(rt, layout.Get(), it.start,
                                                   it.colorRgb, it.outline, it.outlineColorRgb, it.outlineWidth * dpi_);
            }
        }
    };

    for (size_t i = 0; i < items_.size(); ++i) {
        if (textEditing_ && static_cast<int>(i) == textEditIdx_) continue;
        drawOneItem(items_[i], false);
    }
    if (drawing_ && draftItem_.tool != Tool::Laser && draftItem_.tool != Tool::Spotlight &&
        draftItem_.tool != Tool::Step && draftItem_.tool != Tool::Text) {
        drawOneItem(draftItem_, true);
    }

    // 选中态虚线高亮框 + 文字右下角缩放圆点手柄（与截图模式 100% 一致）
    if (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
        const auto& sel = items_[selectedItem_];
        D2D1_RECT_F b = boundsOfItem(sel);
        float pad = 4.0f * dpi_;
        b.left -= pad; b.top -= pad; b.right += pad; b.bottom += pad;
        ComPtr<ID2D1SolidColorBrush> selBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.95f), &selBr))) {
            rt->DrawRectangle(b, selBr.Get(), 1.5f * dpi_, dashStyle);
            if (sel.tool == Tool::Text) {
                ComPtr<ID2D1SolidColorBrush> whiteBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                    D2D1_ELLIPSE hdl = D2D1::Ellipse(D2D1::Point2F(b.right, b.bottom), 5.0f * dpi_, 5.0f * dpi_);
                    rt->FillEllipse(hdl, whiteBr.Get());
                    rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                }
            }
        }
    }

    // 正在编辑的多行文字（与截图模式完全一致：纯净柔和蓝色虚线框、无灰底遮挡 + 选区高亮 + 闪烁光标 + 右下角缩放手柄）
    if (textEditing_) {
        const float fs = activeFontSize_ * dpi_;
        D2D1_RECT_F tb{}, box{};
        measureActiveTextBounds(tb, box);
        ComPtr<ID2D1SolidColorBrush> boxBd, selBg, caretBr, whiteBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.90f), &boxBd)) &&
            SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.38f), &selBg)) &&
            SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(activeColor_, 1.0f), &caretBr)) &&
            SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
            rt->DrawRectangle(box, boxBd.Get(), 1.2f * dpi_, dashStyle);
            // 右下角缩放手柄（与截图模式一致）
            D2D1_ELLIPSE hdl = D2D1::Ellipse(D2D1::Point2F(box.right, box.bottom), 5.0f * dpi_, 5.0f * dpi_);
            rt->FillEllipse(hdl, whiteBr.Get());
            rt->DrawEllipse(hdl, boxBd.Get(), 1.8f * dpi_);

            auto layout = AnnotationDocument::createTextLayout(textBuf_.empty() ? L" " : textBuf_, fs, activeBold_, activeItalic_, activeFontFamily_);
            if (layout) {
                size_t s0 = std::min(textAnchor_, textCaret_);
                size_t s1 = std::max(textAnchor_, textCaret_);
                if (s1 > s0 && !textBuf_.empty()) {
                    UINT32 actual = 0;
                    layout->HitTestTextRange(static_cast<UINT32>(s0), static_cast<UINT32>(s1 - s0),
                                             textPos_.x, textPos_.y, nullptr, 0, &actual);
                    if (actual > 0) {
                        std::vector<DWRITE_HIT_TEST_METRICS> hms(actual);
                        if (SUCCEEDED(layout->HitTestTextRange(static_cast<UINT32>(s0), static_cast<UINT32>(s1 - s0),
                                                               textPos_.x, textPos_.y, hms.data(), actual, &actual))) {
                            for (UINT32 k = 0; k < actual; ++k) {
                                rt->FillRectangle(D2D1::RectF(hms[k].left, hms[k].top,
                                                              hms[k].left + hms[k].width, hms[k].top + hms[k].height),
                                                  selBg.Get());
                            }
                        }
                    }
                }
                if (!textBuf_.empty()) {
                    AnnotationDocument::drawStyledText(rt, layout.Get(), textPos_,
                                                       activeColor_, activeOutline_, activeOutlineColor_, activeOutlineWidth_ * dpi_);
                }
                if (((now - textBlinkBase_) / 530) % 2 == 0) {
                    float cx = 0.0f, cy = 0.0f;
                    DWRITE_HIT_TEST_METRICS htm{};
                    UINT32 pos = static_cast<UINT32>(std::min(textCaret_, textBuf_.size()));
                    if (SUCCEEDED(layout->HitTestTextPosition(pos, FALSE, &cx, &cy, &htm))) {
                        float x0 = textPos_.x + cx;
                        float y0 = textPos_.y + cy;
                        float ch = (htm.height > 2.0f) ? htm.height : (fs * 1.15f);
                        rt->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x0, y0 + ch), caretBr.Get(), 2.0f * dpi_);
                    }
                }
            }
        }
    }

    // 马赛克/模糊涂抹模式：在画布光标处绘制圆形笔刷大小预览圈
    if (!clickThrough_ && !textEditing_ && (tool_ == Tool::Mosaic || tool_ == Tool::Blur) && maskBrushMode_) {
        float r = maskBrushDiameter(activeStrokeW_) * dpi_ * 0.5f;
        D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F((float)cursorLocal_.x, (float)cursorLocal_.y), r, r);
        ComPtr<ID2D1SolidColorBrush> outerBr, innerBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.60f), &outerBr)) &&
            SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), &innerBr))) {
            rt->DrawEllipse(el, outerBr.Get(), 2.4f * dpi_);
            rt->DrawEllipse(el, innerBr.Get(), 1.2f * dpi_);
        }
    }

    // 聚光灯模式（叠加在批注之上，可清晰照亮局部区域）
    if (!clickThrough_ && tool_ == Tool::Spotlight) {
        float sr = spotlightRadius_ * dpi_;
        ComPtr<ID2D1RectangleGeometry> fullGeo;
        ComPtr<ID2D1EllipseGeometry> holeGeo;
        ComPtr<ID2D1PathGeometry> maskGeo;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(gfx().d2d->CreateRectangleGeometry(D2D1::RectF(0, 0, (float)W, (float)H), &fullGeo)) &&
            SUCCEEDED(gfx().d2d->CreateEllipseGeometry(
                D2D1::Ellipse(D2D1::Point2F((float)cursorLocal_.x, (float)cursorLocal_.y), sr, sr), &holeGeo)) &&
            SUCCEEDED(gfx().d2d->CreatePathGeometry(&maskGeo)) &&
            SUCCEEDED(maskGeo->Open(&sink))) {
            fullGeo->CombineWithGeometry(holeGeo.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get());
            sink->Close();
            ComPtr<ID2D1SolidColorBrush> darkBr, rimBr;
            if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x020617, 0.68f), &darkBr)) &&
                SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.78f), &rimBr))) {
                rt->FillGeometry(maskGeo.Get(), darkBr.Get());
                rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F((float)cursorLocal_.x, (float)cursorLocal_.y), sr, sr),
                                rimBr.Get(), 2.0f * dpi_);
            }
        }
    }

    // 激光笔发光渐隐尾迹（支持自选颜色与粗细）
    if (laserTrail_.size() >= 2) {
        constexpr float kLaserLife = 1200.0f;
        ComPtr<ID2D1SolidColorBrush> glowBr, coreBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(activeColor_, 1.0f), &glowBr)) &&
            SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0xFFF8F8, 1.0f), &coreBr))) {
            float baseW = laserWidth_ * dpi_;
            for (size_t i = 1; i < laserTrail_.size(); ++i) {
                float age = static_cast<float>(now - laserTrail_[i].tickMs);
                float life = std::clamp(1.0f - age / kLaserLife, 0.0f, 1.0f);
                if (life <= 0.01f) continue;
                if (std::hypot(laserTrail_[i].pt.x - laserTrail_[i - 1].pt.x,
                               laserTrail_[i].pt.y - laserTrail_[i - 1].pt.y) > 140.0f * dpi_) continue;
                glowBr->SetOpacity(life * 0.48f);
                coreBr->SetOpacity(life * 0.96f);
                rt->DrawLine(laserTrail_[i - 1].pt, laserTrail_[i].pt, glowBr.Get(), baseW * (0.8f + 1.4f * life), roundStyle);
                rt->DrawLine(laserTrail_[i - 1].pt, laserTrail_[i].pt, coreBr.Get(), baseW * (0.28f + 0.45f * life), roundStyle);
            }
            const auto& tip = laserTrail_.back();
            float tipLife = std::clamp(1.0f - static_cast<float>(now - tip.tickMs) / kLaserLife, 0.0f, 1.0f);
            if (tipLife > 0.05f) {
                glowBr->SetOpacity(tipLife * 0.55f);
                coreBr->SetOpacity(tipLife);
                rt->FillEllipse(D2D1::Ellipse(tip.pt, baseW * 1.45f, baseW * 1.45f), glowBr.Get());
                rt->FillEllipse(D2D1::Ellipse(tip.pt, baseW * 0.62f, baseW * 0.62f), coreBr.Get());
            }
        }
    }

    // 鼠标点击扩散波纹
    if (showRipple_ && !ripples_.empty()) {
        constexpr float kRippleLife = 480.0f;
        ComPtr<ID2D1SolidColorBrush> rpBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &rpBr))) {
            for (const auto& r : ripples_) {
                float t = std::clamp(static_cast<float>(now - r.startMs) / kRippleLife, 0.0f, 1.0f);
                if (t >= 1.0f) continue;
                float rad = (8.0f + 34.0f * t) * dpi_;
                rpBr->SetColor(colorFromRGB(r.colorRgb, (1.0f - t) * 0.85f));
                rt->DrawEllipse(D2D1::Ellipse(r.pt, rad, rad), rpBr.Get(), (3.0f - 1.8f * t) * dpi_);
            }
        }
    }

    // 按键显示 OSD 胶囊（位于悬浮条上方，避开二级属性条）
    if (showKeyOsd_ && !keyOsdText_.empty() && now < keyOsdUntil_) {
        float remain = static_cast<float>(keyOsdUntil_ - now);
        float alpha = (remain < 350.0f) ? (remain / 350.0f) : 1.0f;
        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     20.0f * dpi_, L"en-US", &fmt))) {
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(gfx().dwrite->CreateTextLayout(keyOsdText_.c_str(), static_cast<UINT32>(keyOsdText_.size()),
                                                         fmt.Get(), 500.0f * dpi_, 60.0f * dpi_, &layout))) {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                float padX = 18.0f * dpi_, padY = 8.0f * dpi_;
                float tw = tm.widthIncludingTrailingWhitespace + padX * 2.0f;
                float th = tm.height + padY * 2.0f;
                float extra = clickThrough_ ? 0.0f : static_cast<float>(subBarH_ + px(8.0f));
                if (!clickThrough_ && outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) {
                    extra += static_cast<float>(outlineBarH_ + px(6.0f));
                }
                float cx = static_cast<float>(primaryMon_.left - virtualBounds_.left) + rectW(primaryMon_) * 0.5f;
                float cy = static_cast<float>(primaryMon_.bottom - virtualBounds_.top) - barH_ - extra - px(46.0f) - th * 0.5f;
                D2D1_RECT_F box = D2D1::RectF(cx - tw * 0.5f, cy - th * 0.5f, cx + tw * 0.5f, cy + th * 0.5f);
                ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, fgBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.88f * alpha), &bgBr)) &&
                    SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.75f * alpha), &bdBr)) &&
                    SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, alpha), &fgBr))) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(box, 10.0f * dpi_, 10.0f * dpi_), bgBr.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 10.0f * dpi_, 10.0f * dpi_), bdBr.Get(), 1.4f * dpi_);
                    rt->DrawTextLayout(D2D1::Point2F(box.left + padX, box.top + padY), layout.Get(), fgBr.Get());
                }
            }
        }
    }

    // 悬停在主条、二级条按钮或拖动条上时绘制名称提示胶囊
    const wchar_t* tip = nullptr;
    float tipCx = 0.0f, tipTopY = 0.0f;
    if (hoverMain_ >= 0 && hoverMain_ < MbCount && barHwnd_) {
        static constexpr StrId kMainTipIds[MbCount] = {
            StrId::PresPass,
            StrId::PresLaser,
            StrId::ToolGroupShape,
            StrId::ToolGroupBrush,
            StrId::ToolGroupMask,
            StrId::PresMagnifier,
            StrId::PresStep,
            StrId::PresText,
            StrId::PresSpotlight,
            StrId::PresBoard,
            StrId::PresRipple,
            StrId::PresKeyOsd,
            StrId::ToolUndo,
            StrId::ToolRedo,
            StrId::PresClear,
            StrId::PresExit,
        };
        RECT barScr{};
        GetWindowRect(barHwnd_, &barScr);
        RECT br = mainButtonRect(hoverMain_);
        tip = tr(kMainTipIds[hoverMain_]);
        tipCx = static_cast<float>(barScr.left - virtualBounds_.left + (br.left + br.right) / 2);
        tipTopY = static_cast<float>((outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_))
                                     ? (barScr.top - subBarH_ - outlineBarH_ - px(16.0f) - virtualBounds_.top)
                                     : ((subBarHwnd_ && IsWindowVisible(subBarHwnd_))
                                        ? (barScr.top - subBarH_ - px(10.0f) - virtualBounds_.top)
                                        : (barScr.top - virtualBounds_.top)));
    } else if (hoverSub_ >= 0 && hoverSub_ < static_cast<int>(subBtns_.size()) && subBarHwnd_) {
        RECT subScr{};
        GetWindowRect(subBarHwnd_, &subScr);
        const RECT& br = subBtns_[hoverSub_].rc;
        tip = subBtns_[hoverSub_].tip;
        tipCx = static_cast<float>(subScr.left - virtualBounds_.left + (br.left + br.right) / 2);
        tipTopY = static_cast<float>((outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_))
                                     ? (subScr.top - outlineBarH_ - px(6.0f) - virtualBounds_.top)
                                     : (subScr.top - virtualBounds_.top));
    } else if (hoverSlider_ && !draggingSlider_ && subBarHwnd_) {
        RECT subScr{};
        GetWindowRect(subBarHwnd_, &subScr);
        const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
        const Tool effTool = hasSel ? items_[selectedItem_].tool : tool_;
        tip = (!hasSel && !textEditing_ && tool_ == Tool::Spotlight) ? tr(StrId::SliderSpot)
            : (!hasSel && !textEditing_ && tool_ == Tool::Laser)     ? tr(StrId::SliderLaser)
            : (effTool == Tool::Text || textEditing_)                ? tr(StrId::SliderFont)
            : (effTool == Tool::Step)                                ? tr(StrId::SliderStep)
            : (effTool == Tool::Magnifier)                           ? tr(StrId::SliderZoom)
            : (effTool == Tool::Mosaic || effTool == Tool::Blur)     ? tr(StrId::SliderMask)
                                                                     : tr(StrId::SliderStroke);
        tipCx = static_cast<float>(subScr.left - virtualBounds_.left + (subSliderTrack_.left + subSliderTrack_.right) / 2);
        tipTopY = static_cast<float>((outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_))
                                     ? (subScr.top - outlineBarH_ - px(6.0f) - virtualBounds_.top)
                                     : (subScr.top - virtualBounds_.top));
    } else if (hoverOutline_ >= 0 && hoverOutline_ < static_cast<int>(outlineBtns_.size()) && outlineBarHwnd_) {
        RECT outScr{};
        GetWindowRect(outlineBarHwnd_, &outScr);
        const RECT& br = outlineBtns_[hoverOutline_].rc;
        tip = outlineBtns_[hoverOutline_].tip;
        tipCx = static_cast<float>(outScr.left - virtualBounds_.left + (br.left + br.right) / 2);
        tipTopY = static_cast<float>(outScr.top - virtualBounds_.top);
    } else if (hoverOutlineSlider_ && !draggingOutlineSlider_ && outlineBarHwnd_) {
        RECT outScr{};
        GetWindowRect(outlineBarHwnd_, &outScr);
        tip = tr(StrId::SliderOutline);
        tipCx = static_cast<float>(outScr.left - virtualBounds_.left + (outlineSliderTrack_.left + outlineSliderTrack_.right) / 2);
        tipTopY = static_cast<float>(outScr.top - virtualBounds_.top);
    }

    if (tip && tip[0] != L'\0') {
        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     12.0f * dpi_, L"zh-CN", &fmt))) {
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(gfx().dwrite->CreateTextLayout(tip, static_cast<UINT32>(wcslen(tip)),
                                                         fmt.Get(), 400.0f * dpi_, 40.0f * dpi_, &layout))) {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                float padX = 9.0f * dpi_, padY = 4.0f * dpi_;
                float tw = tm.widthIncludingTrailingWhitespace + padX * 2.0f;
                float th = tm.height + padY * 2.0f;
                float tx = std::clamp(tipCx - tw * 0.5f, 8.0f * dpi_, std::max(8.0f * dpi_, static_cast<float>(W) - tw - 8.0f * dpi_));
                float ty = tipTopY - th - 8.0f * dpi_;
                D2D1_RECT_F tr = D2D1::RectF(tx, ty, tx + tw, ty + th);
                ComPtr<ID2D1SolidColorBrush> tBg, tBd, tFg;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.94f), &tBg)) &&
                    SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.90f), &tBd)) &&
                    SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &tFg))) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(tr, 5.0f * dpi_, 5.0f * dpi_), tBg.Get());
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(tr, 5.0f * dpi_, 5.0f * dpi_), tBd.Get(), 1.0f * dpi_);
                    rt->DrawTextLayout(D2D1::Point2F(tx + padX, ty + padY), layout.Get(), tFg.Get());
                }
            }
        }
    }

    HRESULT hrEnd = rt->EndDraw();

    if (useGpuCanvas_ && gpu_ && gpu_->swapChain) {
        HRESULT hrPres = gpu_->swapChain->Present(0, 0);
        if (hrEnd == D2DERR_RECREATE_TARGET ||
            hrPres == DXGI_ERROR_DEVICE_REMOVED ||
            hrPres == DXGI_ERROR_DEVICE_RESET) {
            // 极端显卡驱动重置（TDR）：安全重建 GPU 表面，绝不崩溃
            desktopSnapBrush_.Reset();
            desktopSnapBmp_.Reset();
            if (gpu_) {
                gpu_->release();
                gpu_.reset();
            }
            if (initGpuSurface()) {
                if (!desktopSnap_.empty()) ensureDesktopSnap();
            }
        }
    } else {
        POINT ptDst{ virtualBounds_.left, virtualBounds_.top };
        SIZE szWnd{ W, H };
        POINT ptSrc{ 0, 0 };
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(canvasHwnd_, nullptr, &ptDst, &szWnd, memDc_, &ptSrc, 0, &bf, ULW_ALPHA);
    }
    dirty_ = false;
}

RECT PresenterSession::mainButtonRect(int idx) const {
    int bw = px(30.0f);
    int gap = px(4.0f);
    int x = px(8.0f) + idx * (bw + gap);
    int y = (barH_ - px(28.0f)) / 2;
    return RECT{ x, y, x + bw, y + px(28.0f) };
}

int PresenterSession::hitMainButton(POINT pt) const {
    for (int i = 0; i < MbCount; ++i) {
        RECT r = mainButtonRect(i);
        if (PtInRect(&r, pt)) return i;
    }
    return -1;
}

int PresenterSession::hitSubButton(POINT pt) const {
    for (size_t i = 0; i < subBtns_.size(); ++i) {
        if (PtInRect(&subBtns_[i].rc, pt)) return static_cast<int>(i);
    }
    return -1;
}

int PresenterSession::hitOutlineButton(POINT pt) const {
    for (size_t i = 0; i < outlineBtns_.size(); ++i) {
        if (PtInRect(&outlineBtns_[i].rc, pt)) return static_cast<int>(i);
    }
    return -1;
}

void PresenterSession::drawBar(HDC dc) {
    if (!uiRt_ && !ensureSurface()) return;
    RECT rc{ 0, 0, barW_, barH_ };
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, barW_, barH_);
    HGDIOBJ old = SelectObject(mem, bmp);

    if (SUCCEEDED(uiRt_->BindDC(mem, &rc))) {
        uiRt_->BeginDraw();
        uiRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        uiRt_->Clear(D2D1::ColorF(0x1E293B, 1.0f));

        ComPtr<ID2D1SolidColorBrush> borderBr, hoverBr, activeBr, passBr, dotBr, dotActBr;
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.90f), &borderBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x334155, 0.96f), &hoverBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x0284C7, 0.96f), &activeBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0xD97706, 0.96f), &passBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x94A3B8, 0.90f), &dotBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0xE0F2FE, 0.96f), &dotActBr);

        uiRt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, barW_ - 0.5f, barH_ - 0.5f), borderBr.Get(), 1.0f);

        ComPtr<IDWriteTextFormat> fmt;
        gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                       12.5f * dpi_, L"zh-CN", &fmt);
        if (fmt) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        const bool inShape = (tool_ == Tool::Rect || tool_ == Tool::Ellipse || tool_ == Tool::Line || tool_ == Tool::Arrow);
        const bool inBrush = (tool_ == Tool::Pen || tool_ == Tool::Highlighter);
        const bool inMask  = (tool_ == Tool::Mosaic || tool_ == Tool::Blur);

        for (int i = 0; i < MbCount; ++i) {
            RECT r = mainButtonRect(i);
            D2D1_RECT_F br = D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom);
            bool on = (i == MbPass && clickThrough_) ||
                      (!clickThrough_ && i == MbLaser && tool_ == Tool::Laser) ||
                      (!clickThrough_ && i == MbGroupShape && inShape) ||
                      (!clickThrough_ && i == MbGroupBrush && inBrush) ||
                      (!clickThrough_ && i == MbGroupMask && inMask) ||
                      (!clickThrough_ && i == MbMagnifier && tool_ == Tool::Magnifier) ||
                      (!clickThrough_ && i == MbStep && tool_ == Tool::Step) ||
                      (!clickThrough_ && i == MbText && tool_ == Tool::Text) ||
                      (!clickThrough_ && i == MbSpotlight && tool_ == Tool::Spotlight) ||
                      (i == MbBoard && board_ != BoardMode::Transparent) ||
                      (i == MbRipple && showRipple_) ||
                      (i == MbKeyOsd && showKeyOsd_);

            if (on) {
                uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 5.0f * dpi_, 5.0f * dpi_),
                                            (i == MbPass && clickThrough_) ? passBr.Get() : activeBr.Get());
            } else if (i == hoverMain_ || i == downMain_) {
                uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 5.0f * dpi_, 5.0f * dpi_), hoverBr.Get());
            }

            D2D1_COLOR_F fg = D2D1::ColorF(0xF1F5F9);
            if (i == MbExit) fg = D2D1::ColorF(0xF87171);
            else if (i == MbUndo && undoStack_.empty()) fg = D2D1::ColorF(0x64748B);
            else if (i == MbRedo && redoStack_.empty()) fg = D2D1::ColorF(0x64748B);

            if (i == MbGroupShape) {
                int g = (lastShapeTool_ == Tool::Ellipse) ? 1
                      : (lastShapeTool_ == Tool::Line)    ? 7
                      : (lastShapeTool_ == Tool::Arrow)   ? 2 : 0;
                drawVectorGlyphD2D(uiRt_.Get(), br, g, fg, dpi_);
            } else if (i == MbGroupBrush) {
                drawVectorGlyphD2D(uiRt_.Get(), br, (lastBrushTool_ == Tool::Highlighter) ? 4 : 3, fg, dpi_);
            } else if (i == MbGroupMask) {
                drawVectorGlyphD2D(uiRt_.Get(), br, (lastMaskTool_ == Tool::Blur) ? 6 : 5, fg, dpi_);
            } else if (i == MbMagnifier) {
                drawVectorGlyphD2D(uiRt_.Get(), br, 8, fg, dpi_);
            } else if (i == MbStep) {
                ComPtr<ID2D1SolidColorBrush> fgBr;
                uiRt_->CreateSolidColorBrush(fg, &fgBr);
                float cx = (br.left + br.right) * 0.5f, cy = (br.top + br.bottom) * 0.5f;
                float rad = 7.4f * dpi_;
                uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), fgBr.Get(), 1.6f * dpi_);
                ComPtr<IDWriteTextFormat> nfmt;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                             10.5f * dpi_, L"en-US", &nfmt))) {
                    nfmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    nfmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    uiRt_->DrawTextW(L"1", 1, nfmt.Get(), br, fgBr.Get());
                }
            } else if (fmt) {
                const wchar_t* lbl = L"";
                switch (i) {
                case MbPass:      lbl = tr(StrId::GlyphPass);   break;
                case MbLaser:     lbl = tr(StrId::GlyphLaser);  break;
                case MbText:      lbl = L"T";                   break;
                case MbSpotlight: lbl = tr(StrId::GlyphSpot);   break;
                case MbBoard:     lbl = tr(StrId::GlyphBoard);  break;
                case MbRipple:    lbl = tr(StrId::GlyphRipple); break;
                case MbKeyOsd:    lbl = tr(StrId::GlyphKeyOsd); break;
                case MbUndo:      lbl = L"↶";                   break;
                case MbRedo:      lbl = L"↷";                   break;
                case MbClear:     lbl = tr(StrId::GlyphClear);  break;
                case MbExit:      lbl = L"✕";                   break;
                default: break;
                }
                ComPtr<ID2D1SolidColorBrush> fgBr;
                uiRt_->CreateSolidColorBrush(fg, &fgBr);
                size_t llen = wcslen(lbl);
                if (llen >= 2) {
                    ComPtr<IDWriteTextFormat> sfmt;
                    if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                                 10.5f * dpi_, L"en-US", &sfmt))) {
                        sfmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        sfmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        uiRt_->DrawTextW(lbl, static_cast<UINT32>(llen), sfmt.Get(), br, fgBr.Get());
                    }
                } else {
                    uiRt_->DrawTextW(lbl, static_cast<UINT32>(llen), fmt.Get(), br, fgBr.Get());
                }
            }

            if (i == MbGroupShape || i == MbGroupBrush || i == MbGroupMask) {
                uiRt_->FillEllipse(D2D1::Ellipse(
                    D2D1::Point2F(br.right - 4.0f * dpi_, br.bottom - 4.0f * dpi_),
                    1.6f * dpi_, 1.6f * dpi_), on ? dotActBr.Get() : dotBr.Get());
            }
        }
        uiRt_->EndDraw();
    }

    BitBlt(dc, 0, 0, barW_, barH_, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void PresenterSession::drawSubBar(HDC dc) {
    if (!uiRt_ && !ensureSurface()) return;
    RECT rc{ 0, 0, subBarW_, subBarH_ };
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, subBarW_, subBarH_);
    HGDIOBJ old = SelectObject(mem, bmp);

    if (SUCCEEDED(uiRt_->BindDC(mem, &rc))) {
        uiRt_->BeginDraw();
        uiRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        uiRt_->Clear(D2D1::ColorF(0x1E293B, 1.0f));

        ComPtr<ID2D1SolidColorBrush> borderBr, hoverBr, activeBr, dotBr, ringBr;
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.90f), &borderBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x334155, 0.96f), &hoverBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x0284C7, 0.96f), &activeBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0xE2E8F0, 1.0f), &dotBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &ringBr);

        uiRt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, subBarW_ - 0.5f, subBarH_ - 0.5f), borderBr.Get(), 1.0f);

        ComPtr<IDWriteTextFormat> lblFmt;
        gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                       11.5f * dpi_, L"zh-CN", &lblFmt);
        if (lblFmt) {
            lblFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            lblFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
        const bool selIsText = hasSel && items_[selectedItem_].tool == Tool::Text;
        const Tool effTool = hasSel ? items_[selectedItem_].tool : tool_;
        const uint32_t curCol = hasSel ? items_[selectedItem_].colorRgb : activeColor_;
        const bool curBold    = textEditing_ ? activeBold_    : (selIsText ? items_[selectedItem_].bold    : activeBold_);
        const bool curItalic  = textEditing_ ? activeItalic_  : (selIsText ? items_[selectedItem_].italic  : activeItalic_);
        const bool curOutline = textEditing_ ? activeOutline_ : (selIsText ? items_[selectedItem_].outline : activeOutline_);

        if (!hasSel && !textEditing_ && tool_ == Tool::Spotlight && lblFmt) {
            const wchar_t* apLbl = tr(StrId::LblAperture);
            uiRt_->DrawTextW(apLbl, static_cast<UINT32>(wcslen(apLbl)), lblFmt.Get(),
                             D2D1::RectF(6.0f * dpi_, 0.0f, 44.0f * dpi_, (float)subBarH_), dotBr.Get());
        }

        auto inPal = [](uint32_t rgb) {
            for (uint32_t c : kPalette) if (c == rgb) return true;
            return false;
        };

        for (size_t i = 0; i < subBtns_.size(); ++i) {
            const auto& b = subBtns_[i];
            D2D1_RECT_F br = D2D1::RectF((float)b.rc.left, (float)b.rc.top, (float)b.rc.right, (float)b.rc.bottom);
            float cx = (br.left + br.right) * 0.5f;
            float cy = (br.top + br.bottom) * 0.5f;
            bool hov = (hoverSub_ == static_cast<int>(i));

            if (b.id == SubBtnId::ToolRect || b.id == SubBtnId::ToolEllipse ||
                b.id == SubBtnId::ToolLine || b.id == SubBtnId::ToolArrow ||
                b.id == SubBtnId::ToolPen || b.id == SubBtnId::ToolHighlighter ||
                b.id == SubBtnId::ToolMosaic || b.id == SubBtnId::ToolBlur ||
                b.id == SubBtnId::MaskBrush || b.id == SubBtnId::MaskRect) {
                bool curBrush = hasSel ? !items_[selectedItem_].pts.empty() : maskBrushMode_;
                bool on = (b.id == SubBtnId::ToolRect        && effTool == Tool::Rect) ||
                          (b.id == SubBtnId::ToolEllipse     && effTool == Tool::Ellipse) ||
                          (b.id == SubBtnId::ToolLine        && effTool == Tool::Line) ||
                          (b.id == SubBtnId::ToolArrow       && effTool == Tool::Arrow) ||
                          (b.id == SubBtnId::ToolPen         && effTool == Tool::Pen) ||
                          (b.id == SubBtnId::ToolHighlighter && effTool == Tool::Highlighter) ||
                          (b.id == SubBtnId::ToolMosaic      && effTool == Tool::Mosaic) ||
                          (b.id == SubBtnId::ToolBlur        && effTool == Tool::Blur) ||
                          (b.id == SubBtnId::MaskBrush       && curBrush) ||
                          (b.id == SubBtnId::MaskRect        && !curBrush);
                if (on) uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), activeBr.Get());
                else if (hov) uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), hoverBr.Get());

                int glyph = (b.id == SubBtnId::ToolRect) ? 0
                          : (b.id == SubBtnId::ToolEllipse) ? 1
                          : (b.id == SubBtnId::ToolLine) ? 7
                          : (b.id == SubBtnId::ToolArrow) ? 2
                          : (b.id == SubBtnId::ToolPen) ? 3
                          : (b.id == SubBtnId::ToolHighlighter) ? 4
                          : (b.id == SubBtnId::ToolMosaic) ? 5
                          : (b.id == SubBtnId::ToolBlur) ? 6
                          : (b.id == SubBtnId::MaskBrush) ? 9 : 10;
                drawVectorGlyphD2D(uiRt_.Get(), br, glyph, D2D1::ColorF(0xF1F5F9), dpi_);
            } else if (b.id == SubBtnId::TextFont) {
                ComPtr<ID2D1SolidColorBrush> boxBg, boxBd, arrowBr;
                uiRt_->CreateSolidColorBrush(hov ? D2D1::ColorF(0x334155, 0.98f) : D2D1::ColorF(0x0F172A, 0.60f), &boxBg);
                uiRt_->CreateSolidColorBrush(hov ? D2D1::ColorF(0x38BDF8, 0.95f) : D2D1::ColorF(0x64748B, 0.85f), &boxBd);
                uiRt_->CreateSolidColorBrush(D2D1::ColorF(0xCBD5E1, 0.95f), &arrowBr);
                uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), boxBg.Get());
                uiRt_->DrawRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), boxBd.Get(), 1.0f * dpi_);

                const std::wstring& curFam = textEditing_ ? activeFontFamily_
                                           : (selIsText ? items_[selectedItem_].fontFamily : activeFontFamily_);
                std::wstring lbl = friendlyFontLabel(curFam);
                ComPtr<IDWriteTextFormat> ff;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                             11.5f * dpi_, L"zh-CN", &ff))) {
                    ff->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                    ff->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ff->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    ComPtr<IDWriteInlineObject> ellip;
                    if (SUCCEEDED(gfx().dwrite->CreateEllipsisTrimmingSign(ff.Get(), &ellip))) {
                        DWRITE_TRIMMING tr{};
                        tr.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
                        ff->SetTrimming(&tr, ellip.Get());
                    }
                    D2D1_RECT_F trc = D2D1::RectF(br.left + 6.0f * dpi_, br.top,
                                                  br.right - 16.0f * dpi_, br.bottom);
                    uiRt_->DrawTextW(lbl.c_str(), static_cast<UINT32>(lbl.size()), ff.Get(), trc, dotBr.Get());
                }
                float ax = br.right - 9.5f * dpi_;
                float ay = cy - 1.5f * dpi_;
                ComPtr<ID2D1PathGeometry> tri;
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(ax - 3.2f * dpi_, ay), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(ax + 3.2f * dpi_, ay));
                    sink->AddLine(D2D1::Point2F(ax, ay + 3.8f * dpi_));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    uiRt_->FillGeometry(tri.Get(), arrowBr.Get());
                }
            } else if (b.id == SubBtnId::TextBold || b.id == SubBtnId::TextItalic || b.id == SubBtnId::TextOutline) {
                bool on = (b.id == SubBtnId::TextBold    && curBold) ||
                          (b.id == SubBtnId::TextItalic  && curItalic) ||
                          (b.id == SubBtnId::TextOutline && curOutline);
                if (on) uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), activeBr.Get());
                else if (hov) uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), hoverBr.Get());
                ComPtr<IDWriteTextFormat> tf;
                DWRITE_FONT_WEIGHT wt = (b.id == SubBtnId::TextBold) ? DWRITE_FONT_WEIGHT_EXTRA_BOLD : DWRITE_FONT_WEIGHT_BOLD;
                DWRITE_FONT_STYLE st  = (b.id == SubBtnId::TextItalic) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, wt, st,
                                                             DWRITE_FONT_STRETCH_NORMAL, 12.0f * dpi_, L"zh-CN", &tf))) {
                    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    const wchar_t* s = (b.id == SubBtnId::TextBold) ? L"B"
                                     : (b.id == SubBtnId::TextItalic ? L"I" : tr(StrId::LblOutlineShort));
                    uiRt_->DrawTextW(s, static_cast<UINT32>(wcslen(s)), tf.Get(), br, dotBr.Get());
                }
            } else if (b.id == SubBtnId::CustomColor) {
                float r = 7.2f * dpi_;
                const uint32_t seg[4] = { 0xEF4444, 0xF59E0B, 0x22C55E, 0x3B82F6 };
                const float off = r * 0.36f;
                const float sr = r * 0.45f;
                const D2D1_POINT_2F offs[4] = { {-off, -off}, {off, -off}, {off, off}, {-off, off} };
                for (int k = 0; k < 4; ++k) {
                    ComPtr<ID2D1SolidColorBrush> sb;
                    uiRt_->CreateSolidColorBrush(colorFromRGB(seg[k]), &sb);
                    uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + offs[k].x, cy + offs[k].y), sr, sr), sb.Get());
                }
                ComPtr<ID2D1SolidColorBrush> mb;
                uiRt_->CreateSolidColorBrush(colorFromRGB(curCol), &mb);
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.48f, r * 0.48f), mb.Get());
                bool customSel = !inPal(curCol);
                uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 1.2f * dpi_, r + 1.2f * dpi_),
                                   customSel ? ringBr.Get() : dotBr.Get(),
                                   customSel ? (1.9f * dpi_) : (1.0f * dpi_));
            } else {
                ComPtr<ID2D1SolidColorBrush> cb;
                uiRt_->CreateSolidColorBrush(colorFromRGB(b.rgb), &cb);
                float r = 7.0f * dpi_;
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), cb.Get());
                if (curCol == b.rgb) {
                    uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 2.5f * dpi_, r + 2.5f * dpi_),
                                       ringBr.Get(), 1.8f * dpi_);
                }
            }
        }

        // 与截图工具栏 100% 同款的 Direct2D 抗锯齿圆角水平拖动条 + 光晕滑块 + 实时数值
        if (rectW(subSliderTrack_) > 0) {
            const bool selIsMag = hasSel && items_[selectedItem_].tool == Tool::Magnifier;
            const bool isZoomSlider = selIsMag || (!hasSel && !textEditing_ && tool_ == Tool::Magnifier);
            float minV = 1.0f, maxV = 20.0f, curV = hasSel ? items_[selectedItem_].width : activeStrokeW_;
            if (!hasSel && !textEditing_ && tool_ == Tool::Spotlight) { minV = 70.0f; maxV = 380.0f; curV = spotlightRadius_; }
            else if (!hasSel && !textEditing_ && tool_ == Tool::Laser) { minV = 2.0f; maxV = 16.0f; curV = laserWidth_; }
            else if (isZoomSlider) {
                minV = 1.5f; maxV = 4.0f;
                curV = selIsMag ? items_[selectedItem_].zoom : activeZoom_;
            } else if (textEditing_ || selIsText || (!hasSel && tool_ == Tool::Text)) {
                minV = 12.0f; maxV = 120.0f;
                curV = selIsText ? items_[selectedItem_].fontSize : activeFontSize_;
            }
            float clamped = std::clamp(curV, minV, maxV);
            float ratio = (clamped - minV) / (maxV - minV);
            D2D1_RECT_F tr = D2D1::RectF((float)subSliderTrack_.left, (float)subSliderTrack_.top,
                                         (float)subSliderTrack_.right, (float)subSliderTrack_.bottom);
            float thumbX = tr.left + (tr.right - tr.left) * ratio;
            float midY = (tr.top + tr.bottom) * 0.5f;
            float trR = (tr.bottom - tr.top) * 0.5f;

            ComPtr<ID2D1SolidColorBrush> railBr, fillBr, thumbBr;
            uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.95f), &railBr);
            uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x22C55E, 0.98f), &fillBr);
            uiRt_->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &thumbBr);

            uiRt_->FillRoundedRectangle(D2D1::RoundedRect(tr, trR, trR), railBr.Get());
            D2D1_RECT_F filled = D2D1::RectF(tr.left, tr.top, std::max(tr.left + trR * 2.0f, thumbX), tr.bottom);
            uiRt_->FillRoundedRectangle(D2D1::RoundedRect(filled, trR, trR), fillBr.Get());

            bool slActive = draggingSlider_ || hoverSlider_;
            float thumbR = slActive ? (7.2f * dpi_) : (6.2f * dpi_);
            if (slActive) {
                ComPtr<ID2D1SolidColorBrush> haloBr;
                uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x22C55E, 0.30f), &haloBr);
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR + 3.0f * dpi_, thumbR + 3.0f * dpi_), haloBr.Get());
            }
            uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR, thumbR), thumbBr.Get());
            uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR, thumbR), fillBr.Get(), 1.6f * dpi_);

            wchar_t vbuf[16]{};
            if (isZoomSlider) swprintf_s(vbuf, L"%.1fx", clamped);
            else              swprintf_s(vbuf, L"%d", static_cast<int>(std::lround(clamped)));
            if (lblFmt) {
                D2D1_RECT_F vr = D2D1::RectF(tr.right + 8.0f * dpi_, 0.0f, subBarW_ - 6.0f * dpi_, (float)subBarH_);
                uiRt_->DrawTextW(vbuf, static_cast<UINT32>(wcslen(vbuf)), lblFmt.Get(), vr, dotBr.Get());
            }
        }
        uiRt_->EndDraw();
    }

    BitBlt(dc, 0, 0, subBarW_, subBarH_, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void PresenterSession::drawOutlineBar(HDC dc) {
    if (!uiRt_ && !ensureSurface()) return;
    if (outlineBarW_ <= 0 || outlineBarH_ <= 0) return;
    RECT rc{ 0, 0, outlineBarW_, outlineBarH_ };
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, outlineBarW_, outlineBarH_);
    HGDIOBJ old = SelectObject(mem, bmp);

    if (SUCCEEDED(uiRt_->BindDC(mem, &rc))) {
        uiRt_->BeginDraw();
        uiRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        uiRt_->Clear(D2D1::ColorF(0x1E293B, 1.0f));

        ComPtr<ID2D1SolidColorBrush> borderBr, dotBr, ringBr;
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.90f), &borderBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0xE2E8F0, 1.0f), &dotBr);
        uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &ringBr);
        uiRt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, outlineBarW_ - 0.5f, outlineBarH_ - 0.5f), borderBr.Get(), 1.0f);

        ComPtr<IDWriteTextFormat> lblFmt;
        gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                       11.5f * dpi_, L"zh-CN", &lblFmt);
        if (lblFmt) {
            lblFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            lblFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const wchar_t* outLbl = tr(StrId::LblOutline);
            uiRt_->DrawTextW(outLbl, static_cast<UINT32>(wcslen(outLbl)), lblFmt.Get(),
                             D2D1::RectF(6.0f * dpi_, 0.0f, 42.0f * dpi_, (float)outlineBarH_), dotBr.Get());
        }

        const bool selIsText = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                                items_[selectedItem_].tool == Tool::Text);
        const uint32_t curOutCol = selIsText ? items_[selectedItem_].outlineColorRgb : activeOutlineColor_;
        const float curOutW      = selIsText ? items_[selectedItem_].outlineWidth    : activeOutlineWidth_;

        auto inOutPal = [](uint32_t rgb) {
            for (uint32_t c : kOutlinePalette) if (c == rgb) return true;
            return false;
        };

        for (size_t i = 0; i < outlineBtns_.size(); ++i) {
            const auto& b = outlineBtns_[i];
            float cx = (b.rc.left + b.rc.right) * 0.5f;
            float cy = (b.rc.top + b.rc.bottom) * 0.5f;
            if (b.id == SubBtnId::OutlineCustomColor) {
                float r = 7.2f * dpi_;
                const uint32_t seg[4] = { 0xEF4444, 0xF59E0B, 0x22C55E, 0x3B82F6 };
                const float off = r * 0.36f;
                const float sr = r * 0.45f;
                const D2D1_POINT_2F offs[4] = { {-off, -off}, {off, -off}, {off, off}, {-off, off} };
                for (int k = 0; k < 4; ++k) {
                    ComPtr<ID2D1SolidColorBrush> sb;
                    uiRt_->CreateSolidColorBrush(colorFromRGB(seg[k]), &sb);
                    uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + offs[k].x, cy + offs[k].y), sr, sr), sb.Get());
                }
                ComPtr<ID2D1SolidColorBrush> mb;
                uiRt_->CreateSolidColorBrush(colorFromRGB(curOutCol), &mb);
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.48f, r * 0.48f), mb.Get());
                bool customSel = !inOutPal(curOutCol);
                uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 1.2f * dpi_, r + 1.2f * dpi_),
                                   customSel ? ringBr.Get() : dotBr.Get(),
                                   customSel ? (1.9f * dpi_) : (1.0f * dpi_));
            } else {
                ComPtr<ID2D1SolidColorBrush> cb;
                uiRt_->CreateSolidColorBrush(colorFromRGB(b.rgb), &cb);
                float r = 7.0f * dpi_;
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), cb.Get());
                if (curOutCol == b.rgb) {
                    uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 2.5f * dpi_, r + 2.5f * dpi_),
                                       ringBr.Get(), 1.8f * dpi_);
                }
            }
        }

        // 三级描边粗细拖动条 (1..12)
        if (rectW(outlineSliderTrack_) > 0) {
            float clamped = std::clamp(curOutW, 1.0f, 12.0f);
            float ratio = (clamped - 1.0f) / (12.0f - 1.0f);
            D2D1_RECT_F tr = D2D1::RectF((float)outlineSliderTrack_.left, (float)outlineSliderTrack_.top,
                                         (float)outlineSliderTrack_.right, (float)outlineSliderTrack_.bottom);
            float thumbX = tr.left + (tr.right - tr.left) * ratio;
            float midY = (tr.top + tr.bottom) * 0.5f;
            float trR = (tr.bottom - tr.top) * 0.5f;

            ComPtr<ID2D1SolidColorBrush> railBr, fillBr, thumbBr;
            uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.95f), &railBr);
            uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x22C55E, 0.98f), &fillBr);
            uiRt_->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &thumbBr);

            uiRt_->FillRoundedRectangle(D2D1::RoundedRect(tr, trR, trR), railBr.Get());
            D2D1_RECT_F filled = D2D1::RectF(tr.left, tr.top, std::max(tr.left + trR * 2.0f, thumbX), tr.bottom);
            uiRt_->FillRoundedRectangle(D2D1::RoundedRect(filled, trR, trR), fillBr.Get());

            bool slActive = draggingOutlineSlider_ || hoverOutlineSlider_;
            float thumbR = slActive ? (7.2f * dpi_) : (6.2f * dpi_);
            if (slActive) {
                ComPtr<ID2D1SolidColorBrush> haloBr;
                uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x22C55E, 0.30f), &haloBr);
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR + 3.0f * dpi_, thumbR + 3.0f * dpi_), haloBr.Get());
            }
            uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR, thumbR), thumbBr.Get());
            uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR, thumbR), fillBr.Get(), 1.6f * dpi_);

            wchar_t vbuf[16]{};
            swprintf_s(vbuf, L"%d", static_cast<int>(std::lround(clamped)));
            if (lblFmt) {
                D2D1_RECT_F vr = D2D1::RectF(tr.right + 8.0f * dpi_, 0.0f, outlineBarW_ - 6.0f * dpi_, (float)outlineBarH_);
                uiRt_->DrawTextW(vbuf, static_cast<UINT32>(wcslen(vbuf)), lblFmt.Get(), vr, dotBr.Get());
            }
        }
        uiRt_->EndDraw();
    }

    BitBlt(dc, 0, 0, outlineBarW_, outlineBarH_, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void PresenterSession::onMainButtonClick(int idx) {
    if (textEditing_ && idx != MbBoard && idx != MbRipple && idx != MbKeyOsd) {
        commitTextEdit(true);
    }
    if (idx != MbBoard && idx != MbRipple && idx != MbKeyOsd) {
        selectedItem_ = -1;
        hoverItem_ = -1;
    }
    switch (idx) {
    case MbPass:
        clickThrough_ = !clickThrough_;
        applyClickThroughStyle();
        break;
    case MbLaser:
        clickThrough_ = false; tool_ = Tool::Laser; applyClickThroughStyle();
        break;
    case MbGroupShape:
        clickThrough_ = false; tool_ = lastShapeTool_; applyClickThroughStyle();
        break;
    case MbGroupBrush:
        clickThrough_ = false; tool_ = lastBrushTool_; applyClickThroughStyle();
        break;
    case MbGroupMask:
        clickThrough_ = false; tool_ = lastMaskTool_; applyClickThroughStyle();
        break;
    case MbMagnifier:
        clickThrough_ = false; tool_ = Tool::Magnifier; applyClickThroughStyle();
        break;
    case MbStep:
        clickThrough_ = false; tool_ = Tool::Step; applyClickThroughStyle();
        break;
    case MbText:
        clickThrough_ = false; tool_ = Tool::Text; applyClickThroughStyle();
        break;
    case MbSpotlight:
        if (!clickThrough_ && tool_ == Tool::Spotlight) {
            tool_ = (prevTool_ == Tool::Spotlight) ? Tool::Laser : prevTool_;
        } else {
            if (tool_ != Tool::Spotlight) prevTool_ = tool_;
            clickThrough_ = false;
            tool_ = Tool::Spotlight;
        }
        applyClickThroughStyle();
        break;
    case MbBoard:
        board_ = (board_ == BoardMode::Transparent) ? BoardMode::White
               : (board_ == BoardMode::White ? BoardMode::Black : BoardMode::Transparent);
        dirty_ = true;
        break;
    case MbRipple:
        showRipple_ = !showRipple_;
        dirty_ = true;
        break;
    case MbKeyOsd:
        showKeyOsd_ = !showKeyOsd_;
        dirty_ = true;
        break;
    case MbUndo:
        if (!undoStack_.empty()) {
            redoStack_.push_back(items_);
            items_ = std::move(undoStack_.back());
            undoStack_.pop_back();
            layoutSubBar();
            dirty_ = true;
        }
        break;
    case MbRedo:
        if (!redoStack_.empty()) {
            undoStack_.push_back(items_);
            items_ = std::move(redoStack_.back());
            redoStack_.pop_back();
            layoutSubBar();
            dirty_ = true;
        }
        break;
    case MbClear:
        if (!items_.empty()) {
            pushUndo();
            items_.clear();
        }
        laserTrail_.clear();
        layoutSubBar();
        dirty_ = true;
        break;
    case MbExit:
        stop();
        return;
    }
    if (dirty_) renderCanvas();
    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
}

void PresenterSession::onSubButtonClick(SubBtnId id) {
    bool relayout = false;
    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    const bool selIsText = hasSel && items_[selectedItem_].tool == Tool::Text;

    auto applyColor = [&](uint32_t rgb) {
        activeColor_ = rgb;
        if (hasSel && items_[selectedItem_].tool != Tool::Mosaic && items_[selectedItem_].tool != Tool::Blur) {
            pushUndo();
            items_[selectedItem_].colorRgb = rgb;
        }
    };
    auto applyOutlineColor = [&](uint32_t rgb) {
        activeOutlineColor_ = rgb;
        if (selIsText) {
            pushUndo();
            items_[selectedItem_].outlineColorRgb = rgb;
        }
    };

    switch (id) {
    case SubBtnId::ToolRect:        tool_ = lastShapeTool_ = Tool::Rect; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolEllipse:     tool_ = lastShapeTool_ = Tool::Ellipse; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolLine:        tool_ = lastShapeTool_ = Tool::Line; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolArrow:       tool_ = lastShapeTool_ = Tool::Arrow; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolPen:         tool_ = lastBrushTool_ = Tool::Pen; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolHighlighter: tool_ = lastBrushTool_ = Tool::Highlighter; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolMosaic:
        tool_ = lastMaskTool_ = Tool::Mosaic;
        if (hasSel && items_[selectedItem_].tool == Tool::Blur) {
            pushUndo();
            items_[selectedItem_].tool = Tool::Mosaic;
            buildMaskPatch(items_[selectedItem_]);
        } else {
            selectedItem_ = -1;
        }
        relayout = true;
        break;
    case SubBtnId::ToolBlur:
        tool_ = lastMaskTool_ = Tool::Blur;
        if (hasSel && items_[selectedItem_].tool == Tool::Mosaic) {
            pushUndo();
            items_[selectedItem_].tool = Tool::Blur;
            buildMaskPatch(items_[selectedItem_]);
        } else {
            selectedItem_ = -1;
        }
        relayout = true;
        break;
    case SubBtnId::MaskBrush:
        maskBrushMode_ = true;
        if (tool_ != Tool::Mosaic && tool_ != Tool::Blur) tool_ = lastMaskTool_;
        selectedItem_ = -1;
        relayout = true;
        break;
    case SubBtnId::MaskRect:
        maskBrushMode_ = false;
        if (tool_ != Tool::Mosaic && tool_ != Tool::Blur) tool_ = lastMaskTool_;
        selectedItem_ = -1;
        relayout = true;
        break;
    case SubBtnId::TextFont: {
        POINT menuPt{};
        GetCursorPos(&menuPt);
        RECT btnScr{};
        bool hasBtnScr = false;
        if (subBarHwnd_) {
            RECT subScr{};
            GetWindowRect(subBarHwnd_, &subScr);
            for (const auto& b : subBtns_) {
                if (b.id == SubBtnId::TextFont) {
                    btnScr.left   = subScr.left + b.rc.left;
                    btnScr.top    = subScr.top  + b.rc.top;
                    btnScr.right  = subScr.left + b.rc.right;
                    btnScr.bottom = subScr.top  + b.rc.bottom;
                    menuPt.x = btnScr.left;
                    menuPt.y = btnScr.bottom + 2;
                    hasBtnScr = true;
                    break;
                }
            }
        }
        hoverSub_ = -1;
        dirty_ = true;
        renderCanvas();
        if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
        std::wstring curFam = textEditing_ ? activeFontFamily_
                            : (selIsText ? items_[selectedItem_].fontFamily : activeFontFamily_);
        std::wstring picked;
        if (pickFontFamily(curFam, menuPt, picked, hasBtnScr ? &btnScr : nullptr) && !picked.empty()) {
            activeFontFamily_ = picked;
            if (selIsText) {
                pushUndo();
                items_[selectedItem_].fontFamily = picked;
            }
            if (textEditing_) updateImePos();
        }
        break;
    }
    case SubBtnId::TextBold:
        activeBold_ = !(selIsText ? items_[selectedItem_].bold : activeBold_);
        if (selIsText) {
            pushUndo();
            items_[selectedItem_].bold = activeBold_;
        }
        if (textEditing_) updateImePos();
        break;
    case SubBtnId::TextItalic:
        activeItalic_ = !(selIsText ? items_[selectedItem_].italic : activeItalic_);
        if (selIsText) {
            pushUndo();
            items_[selectedItem_].italic = activeItalic_;
        }
        if (textEditing_) updateImePos();
        break;
    case SubBtnId::TextOutline: {
        bool nextOut = !(selIsText ? items_[selectedItem_].outline : activeOutline_);
        activeOutline_ = nextOut;
        if (nextOut) {
            uint32_t baseCol = selIsText ? items_[selectedItem_].colorRgb : activeColor_;
            int lum = ((baseCol >> 16) & 255) * 299 + ((baseCol >> 8) & 255) * 587 + (baseCol & 255) * 114;
            if (activeOutlineColor_ == baseCol) {
                activeOutlineColor_ = (lum > 180000) ? 0x111827 : 0xFFFFFF;
            }
        }
        if (selIsText) {
            pushUndo();
            items_[selectedItem_].outline = nextOut;
            if (nextOut && items_[selectedItem_].outlineColorRgb == items_[selectedItem_].colorRgb) {
                items_[selectedItem_].outlineColorRgb = activeOutlineColor_;
            }
        }
        relayout = true;
        break;
    }
    case SubBtnId::Color0: case SubBtnId::Color1: case SubBtnId::Color2:
    case SubBtnId::Color3: case SubBtnId::Color4: case SubBtnId::Color5:
    case SubBtnId::Color6: {
        int idx = static_cast<int>(id) - static_cast<int>(SubBtnId::Color0);
        if (idx >= 0 && idx < 7) applyColor(kPalette[idx]);
        break;
    }
    case SubBtnId::CustomColor: {
        uint32_t init = hasSel ? items_[selectedItem_].colorRgb : activeColor_;
        uint32_t picked = init;
        if (pickCustomColor(init, picked)) applyColor(picked);
        break;
    }
    case SubBtnId::OutlineColor0: case SubBtnId::OutlineColor1: case SubBtnId::OutlineColor2:
    case SubBtnId::OutlineColor3: case SubBtnId::OutlineColor4: case SubBtnId::OutlineColor5:
    case SubBtnId::OutlineColor6: {
        int idx = static_cast<int>(id) - static_cast<int>(SubBtnId::OutlineColor0);
        if (idx >= 0 && idx < 7) applyOutlineColor(kOutlinePalette[idx]);
        break;
    }
    case SubBtnId::OutlineCustomColor: {
        uint32_t init = selIsText ? items_[selectedItem_].outlineColorRgb : activeOutlineColor_;
        uint32_t picked = init;
        if (pickCustomColor(init, picked)) applyOutlineColor(picked);
        break;
    }
    }
    if (relayout) layoutSubBar();
    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
    if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
    if (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
    dirty_ = true;
    renderCanvas();
}

void PresenterSession::onAnimTick() {
    if (!active_) return;
    const ULONGLONG now = GetTickCount64();

    bool hadAnim = false;
    if (!laserTrail_.empty()) {
        hadAnim = true;
        laserTrail_.erase(std::remove_if(laserTrail_.begin(), laserTrail_.end(),
            [now](const LaserPoint& p) { return now - p.tickMs >= 1200; }), laserTrail_.end());
    }
    if (!ripples_.empty()) {
        hadAnim = true;
        ripples_.erase(std::remove_if(ripples_.begin(), ripples_.end(),
            [now](const Ripple& r) { return now - r.startMs >= 480; }), ripples_.end());
    }
    if (!keyOsdText_.empty()) {
        if (now >= keyOsdUntil_) {
            keyOsdText_.clear();
            dirty_ = true;
        } else if (keyOsdUntil_ - now < 380) {
            hadAnim = true;
        }
    }
    if (textEditing_) {
        static ULONGLONG sLastBlinkPhase = 0;
        ULONGLONG phase = (now - textBlinkBase_) / 530;
        if (phase != sLastBlinkPhase) {
            sLastBlinkPhase = phase;
            hadAnim = true;
        }
    }

    if (dirty_ || hadAnim) renderCanvas();
}

void PresenterSession::pushRipple(POINT screenPt, bool rightBtn) {
    if (!active_ || !showRipple_) return;
    Ripple r;
    r.pt = D2D1::Point2F(static_cast<float>(screenPt.x - virtualBounds_.left),
                         static_cast<float>(screenPt.y - virtualBounds_.top));
    r.colorRgb = rightBtn ? 0xF97316 : 0x38BDF8;
    r.startMs = GetTickCount64();
    ripples_.push_back(r);
    if (ripples_.size() > 16) ripples_.erase(ripples_.begin());
    dirty_ = true;
}

void PresenterSession::pushKeyOsd(DWORD vkCode) {
    if (!active_ || !showKeyOsd_ || textEditing_) return;
    if (vkCode == VK_CONTROL || vkCode == VK_LCONTROL || vkCode == VK_RCONTROL ||
        vkCode == VK_SHIFT || vkCode == VK_LSHIFT || vkCode == VK_RSHIFT ||
        vkCode == VK_MENU || vkCode == VK_LMENU || vkCode == VK_RMENU ||
        vkCode == VK_LWIN || vkCode == VK_RWIN) {
        return;
    }
    std::wstring name = vkToDisplayName(vkCode);
    if (name.empty()) return;

    std::wstring combo;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) combo += L"Ctrl + ";
    if (GetAsyncKeyState(VK_MENU) & 0x8000)    combo += L"Alt + ";
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000)   combo += L"Shift + ";
    combo += name;

    keyOsdText_ = std::move(combo);
    keyOsdUntil_ = GetTickCount64() + 1800;
    dirty_ = true;
}

LRESULT CALLBACK PresenterSession::mouseHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gActivePresenter && gActivePresenter->active_) {
        if (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
            gActivePresenter->pushRipple(ms->pt, wp == WM_RBUTTONDOWN);
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

LRESULT CALLBACK PresenterSession::keyHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gActivePresenter && gActivePresenter->active_) {
        if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN) {
            const auto* ks = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
            gActivePresenter->pushKeyOsd(ks->vkCode);
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

LRESULT CALLBACK PresenterSession::canvasWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PresenterSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<PresenterSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<PresenterSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleCanvasMsg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK PresenterSession::barWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PresenterSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<PresenterSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<PresenterSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleBarMsg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK PresenterSession::subBarWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PresenterSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<PresenterSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<PresenterSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleSubBarMsg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK PresenterSession::outlineBarWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PresenterSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<PresenterSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<PresenterSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleOutlineBarMsg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT PresenterSession::handleCanvasMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCHITTEST:
        if (clickThrough_) return HTTRANSPARENT;
        break;

    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) {
            if (barHwnd_) SetWindowPos(barHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) {
                SetWindowPos(subBarHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            if (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) {
                SetWindowPos(outlineBarHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT sp{};
            GetCursorPos(&sp);
            POINT lpPt{ sp.x - virtualBounds_.left, sp.y - virtualBounds_.top };
            if (textEditing_) {
                D2D1_RECT_F tb{}, outer{};
                measureActiveTextBounds(tb, outer);
                if (textResizingBox_ || std::hypot(lpPt.x - outer.right, lpPt.y - outer.bottom) <= 10.0f * dpi_) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                    return TRUE;
                }
                bool inTb = (lpPt.x >= tb.left && lpPt.x <= tb.right && lpPt.y >= tb.top && lpPt.y <= tb.bottom);
                bool inOuter = (lpPt.x >= outer.left && lpPt.x <= outer.right && lpPt.y >= outer.top && lpPt.y <= outer.bottom);
                if (textDraggingBox_ || (inOuter && !inTb)) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return TRUE;
                }
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                items_[selectedItem_].tool == Tool::Text) {
                D2D1_RECT_F b = boundsOfItem(items_[selectedItem_]);
                float pad = 4.0f * dpi_;
                if (std::hypot(lpPt.x - (b.right + pad), lpPt.y - (b.bottom + pad)) <= 10.0f * dpi_) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                    return TRUE;
                }
            }
            if (movingItem_ || (tool_ != Tool::Laser && tool_ != Tool::Spotlight && hoverItem_ >= 0)) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return TRUE;
            }
            if (tool_ == Tool::Text) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return TRUE;
        }
        break;

    case WM_IME_STARTCOMPOSITION:
        updateImePos();
        break;

    case WM_LBUTTONDBLCLK: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (textEditing_) {
            D2D1_RECT_F tb{}, outer{};
            measureActiveTextBounds(tb, outer);
            if (pt.x >= tb.left && pt.x <= tb.right && pt.y >= tb.top && pt.y <= tb.bottom) {
                size_t pos = hitTestActiveTextPos(pt);
                size_t l0 = textBuf_.rfind(L'\n', pos > 0 ? pos - 1 : 0);
                size_t start = (l0 == std::wstring::npos || pos == 0) ? 0 : (l0 + 1);
                size_t l1 = textBuf_.find(L'\n', pos);
                size_t end = (l1 == std::wstring::npos) ? textBuf_.size() : l1;
                textAnchor_ = start;
                textCaret_ = end;
                textBlinkBase_ = GetTickCount64();
                dirty_ = true;
                renderCanvas();
            }
            return 0;
        }
        int hit = hitTextItem(pt);
        if (hit >= 0) {
            selectedItem_ = -1;
            tool_ = Tool::Text;
            beginTextEdit(pt, hit);
            if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
            return 0;
        }
        return 0;
    }

    case WM_RBUTTONUP:
        if (textEditing_) {
            commitTextEdit(true);
            return 0;
        }
        if (selectedItem_ >= 0) {
            selectedItem_ = -1;
            layoutSubBar();
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        return 0;

    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        cursorLocal_ = pt;
        if (GetFocus() != hwnd) SetFocus(hwnd);
        if (textEditing_) {
            D2D1_RECT_F tb{}, outer{};
            measureActiveTextBounds(tb, outer);
            if (std::hypot(pt.x - outer.right, pt.y - outer.bottom) <= 10.0f * dpi_) {
                textResizingBox_ = true;
                resizeStartFontSize_ = activeFontSize_;
                resizeStartBaseH_ = std::max(16.0f * dpi_, outer.bottom - textPos_.y);
                SetCapture(hwnd);
                return 0;
            }
            bool inTb = (pt.x >= tb.left && pt.x <= tb.right && pt.y >= tb.top && pt.y <= tb.bottom);
            bool inOuter = (pt.x >= outer.left && pt.x <= outer.right && pt.y >= outer.top && pt.y <= outer.bottom);
            if (inTb) {
                size_t pos = hitTestActiveTextPos(pt);
                textCaret_ = pos;
                if (!(GetKeyState(VK_SHIFT) & 0x8000)) {
                    textAnchor_ = pos;
                }
                textSelecting_ = true;
                textBlinkBase_ = GetTickCount64();
                SetCapture(hwnd);
                updateImePos();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
            if (inOuter) {
                textDraggingBox_ = true;
                textDragLast_ = pt;
                SetCapture(hwnd);
                return 0;
            }
            bool wasBlank = true;
            for (wchar_t ch : textBuf_) {
                if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') { wasBlank = false; break; }
            }
            commitTextEdit(true);
            if (tool_ == Tool::Text && wasBlank) {
                beginTextEdit(pt, -1);
            }
            return 0;
        }

        // 检测是否点中已选中文字图元的右下角缩放圆点手柄（直接拖拽调字号）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Text) {
            const auto& a = items_[selectedItem_];
            D2D1_RECT_F b = boundsOfItem(a);
            float pad = 4.0f * dpi_;
            if (std::hypot(pt.x - (b.right + pad), pt.y - (b.bottom + pad)) <= 10.0f * dpi_) {
                resizeStartFontSize_ = a.fontSize;
                resizeStartBaseH_ = std::max(16.0f * dpi_, (b.bottom + pad) - a.start.y);
                itemDragUndoPushed_ = false;
                resizingTextItem_ = true;
                SetCapture(hwnd);
                return 0;
            }
        }

        // 非激光笔/非聚光灯/非涂抹打码模式下：点中已有图元直接选中/拖动/Delete 删除
        const bool paintingMaskNow = (tool_ == Tool::Mosaic || tool_ == Tool::Blur) && maskBrushMode_;
        if (!paintingMaskNow && tool_ != Tool::Laser && tool_ != Tool::Spotlight) {
            int hit = hitTestItem(pt);
            if (hit >= 0) {
                selectedItem_ = hit;
                if (items_[hit].tool == Tool::Magnifier || items_[hit].tool == Tool::Mosaic || items_[hit].tool == Tool::Blur) {
                    ensureDesktopSnap();
                }
                itemDragLast_ = pt;
                itemDragUndoPushed_ = false;
                movingItem_ = true;
                SetCapture(hwnd);
                layoutSubBar();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
        }

        if (selectedItem_ >= 0) {
            selectedItem_ = -1;
            layoutSubBar();
        }

        if (tool_ == Tool::Text) {
            beginTextEdit(pt, -1);
            return 0;
        }
        if (tool_ == Tool::Step) {
            pushUndo();
            PresItem st;
            st.tool = Tool::Step;
            st.colorRgb = activeColor_;
            st.width = activeStrokeW_;
            st.stepNumber = nextStepNumber();
            st.start = D2D1::Point2F((float)pt.x, (float)pt.y);
            st.end = st.start;
            items_.push_back(std::move(st));
            selectedItem_ = static_cast<int>(items_.size()) - 1;
            layoutSubBar();
            dirty_ = true;
            renderCanvas();
            if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
            return 0;
        }
        if (tool_ == Tool::Laser) {
            drawing_ = true;
            laserTrail_.push_back(LaserPoint{ D2D1::Point2F((float)pt.x, (float)pt.y), GetTickCount64() });
            SetCapture(hwnd);
            dirty_ = true;
            renderCanvas();
        } else if (tool_ != Tool::Spotlight) {
            if (tool_ == Tool::Magnifier || tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                ensureDesktopSnap();
            }
            drawing_ = true;
            draftItem_ = PresItem{};
            draftItem_.tool = tool_;
            draftItem_.colorRgb = activeColor_;
            draftItem_.width = activeStrokeW_;
            draftItem_.zoom = activeZoom_;
            draftItem_.start = D2D1::Point2F((float)pt.x, (float)pt.y);
            draftItem_.end = draftItem_.start;
            if (tool_ == Tool::Pen || tool_ == Tool::Highlighter ||
                ((tool_ == Tool::Mosaic || tool_ == Tool::Blur) && maskBrushMode_)) {
                draftItem_.pts.push_back(draftItem_.start);
                if (tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                    buildMaskPatch(draftItem_);
                }
            }
            SetCapture(hwnd);
            dirty_ = true;
            if (tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                renderCanvas();
            }
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        cursorLocal_ = pt;
        if (textResizingBox_ && textEditing_) {
            float curH = std::max(12.0f * dpi_, static_cast<float>(pt.y) - textPos_.y);
            float nextFs = std::round(std::clamp(resizeStartFontSize_ * (curH / resizeStartBaseH_), 12.0f, 120.0f));
            if (std::fabs(nextFs - activeFontSize_) >= 0.5f) {
                activeFontSize_ = nextFs;
                updateImePos();
                if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
                dirty_ = true;
                renderCanvas();
            }
            return 0;
        }
        if (textSelecting_ && textEditing_) {
            size_t np = hitTestActiveTextPos(pt);
            if (np != textCaret_) {
                textCaret_ = np;
                textBlinkBase_ = GetTickCount64();
                updateImePos();
                dirty_ = true;
                renderCanvas();
            }
            return 0;
        }
        if (textDraggingBox_) {
            textPos_.x += static_cast<float>(pt.x - textDragLast_.x);
            textPos_.y += static_cast<float>(pt.y - textDragLast_.y);
            textDragLast_ = pt;
            updateImePos();
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (resizingTextItem_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
            auto& a = items_[selectedItem_];
            if (a.tool == Tool::Text) {
                float curH = std::max(12.0f * dpi_, static_cast<float>(pt.y) - a.start.y);
                float nextFs = std::round(std::clamp(resizeStartFontSize_ * (curH / resizeStartBaseH_), 12.0f, 120.0f));
                if (std::fabs(nextFs - a.fontSize) >= 0.5f) {
                    if (!itemDragUndoPushed_) { pushUndo(); itemDragUndoPushed_ = true; }
                    a.fontSize = nextFs;
                    activeFontSize_ = nextFs;
                    if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
                    dirty_ = true;
                    renderCanvas();
                }
            }
            return 0;
        }
        if (movingItem_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
            int dx = pt.x - itemDragLast_.x;
            int dy = pt.y - itemDragLast_.y;
            itemDragLast_ = pt;
            if (dx != 0 || dy != 0) {
                if (!itemDragUndoPushed_) { pushUndo(); itemDragUndoPushed_ = true; }
                moveItem(selectedItem_, static_cast<float>(dx), static_cast<float>(dy));
                dirty_ = true;
                // 主动节流直刷（GPU 模式 6ms ~165fps，软件回退模式 12ms），既不被 WM_TIMER 饿死又合并高回报率事件
                const ULONGLONG minInterval = useGpuCanvas_ ? 6 : 12;
                ULONGLONG nowMs = GetTickCount64();
                if (nowMs - lastDragRenderMs_ >= minInterval) {
                    lastDragRenderMs_ = nowMs;
                    renderCanvas();
                }
            }
            return 0;
        }
        if (drawing_) {
            float ex = static_cast<float>(pt.x);
            float ey = static_cast<float>(pt.y);
            if (tool_ == Tool::Laser) {
                laserTrail_.push_back(LaserPoint{ D2D1::Point2F(ex, ey), GetTickCount64() });
                if (laserTrail_.size() > 160) laserTrail_.erase(laserTrail_.begin());
                dirty_ = true;
            } else if (tool_ == Tool::Pen || tool_ == Tool::Highlighter ||
                       ((tool_ == Tool::Mosaic || tool_ == Tool::Blur) && !draftItem_.pts.empty())) {
                D2D1_POINT_2F p{ ex, ey };
                if (draftItem_.pts.empty() ||
                    std::hypot(p.x - draftItem_.pts.back().x, p.y - draftItem_.pts.back().y) >= 2.0f) {
                    draftItem_.pts.push_back(p);
                    dirty_ = true;
                    if (tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                        ULONGLONG nowMs = GetTickCount64();
                        if (nowMs - lastDragRenderMs_ >= 12) {
                            lastDragRenderMs_ = nowMs;
                            buildMaskPatch(draftItem_);
                            renderCanvas();
                        }
                    }
                }
            } else {
                if (GetKeyState(VK_SHIFT) & 0x8000) {
                    float ddx = ex - draftItem_.start.x;
                    float ddy = ey - draftItem_.start.y;
                    if (tool_ == Tool::Rect || tool_ == Tool::Ellipse) {
                        float side = std::max(std::abs(ddx), std::abs(ddy));
                        ex = draftItem_.start.x + (ddx >= 0 ? side : -side);
                        ey = draftItem_.start.y + (ddy >= 0 ? side : -side);
                    } else if (tool_ == Tool::Line || tool_ == Tool::Arrow) {
                        float len = std::hypot(ddx, ddy);
                        if (len > 1.0f) {
                            constexpr float kPi4 = 0.78539816f;
                            float ang = std::round(std::atan2(ddy, ddx) / kPi4) * kPi4;
                            ex = draftItem_.start.x + std::cos(ang) * len;
                            ey = draftItem_.start.y + std::sin(ang) * len;
                        }
                    }
                }
                draftItem_.end = D2D1::Point2F(ex, ey);
                dirty_ = true;
                if (tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                    ULONGLONG nowMs = GetTickCount64();
                    if (nowMs - lastDragRenderMs_ >= 12) {
                        lastDragRenderMs_ = nowMs;
                        buildMaskPatch(draftItem_);
                        renderCanvas();
                    }
                } else if (tool_ == Tool::Magnifier || useGpuCanvas_) {
                    const ULONGLONG minInterval = useGpuCanvas_ ? 6 : 12;
                    ULONGLONG nowMs = GetTickCount64();
                    if (nowMs - lastDragRenderMs_ >= minInterval) {
                        lastDragRenderMs_ = nowMs;
                        renderCanvas();
                    }
                }
            }
        } else if (tool_ == Tool::Spotlight || ((tool_ == Tool::Mosaic || tool_ == Tool::Blur) && maskBrushMode_)) {
            hoverItem_ = -1;
            dirty_ = true;
        } else if (!textEditing_ && tool_ != Tool::Laser) {
            hoverItem_ = hitTestItem(pt);
        } else {
            hoverItem_ = -1;
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (textSelecting_ || textDraggingBox_ || textResizingBox_) {
            textSelecting_ = false;
            textDraggingBox_ = false;
            textResizingBox_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (resizingTextItem_) {
            resizingTextItem_ = false;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (movingItem_) {
            movingItem_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            // 若拖动的是马赛克/模糊块，松手时按新位置刷新局部遮挡像素（放大镜直接走整屏缓存零闪烁实时渲染）
            if (itemDragUndoPushed_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
                auto& it = items_[selectedItem_];
                if (it.tool == Tool::Mosaic || it.tool == Tool::Blur) {
                    buildMaskPatch(it);
                }
            }
            itemDragUndoPushed_ = false;
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (drawing_) {
            drawing_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (draftItem_.tool != Tool::Laser && draftItem_.tool != Tool::Spotlight) {
                float span = std::hypot(draftItem_.end.x - draftItem_.start.x, draftItem_.end.y - draftItem_.start.y);
                if (draftItem_.tool == Tool::Magnifier && span < 8.0f * dpi_) {
                    const float defR = 58.0f * dpi_;
                    D2D1_POINT_2F c = draftItem_.start;
                    draftItem_.start = D2D1::Point2F(c.x - defR, c.y - defR);
                    draftItem_.end   = D2D1::Point2F(c.x + defR, c.y + defR);
                    span = defR * 2.0f;
                }
                const bool isMaskBrush = (draftItem_.tool == Tool::Mosaic || draftItem_.tool == Tool::Blur) &&
                                         !draftItem_.pts.empty();
                bool valid = (draftItem_.tool == Tool::Pen || draftItem_.tool == Tool::Highlighter)
                           ? (draftItem_.pts.size() >= 2)
                           : (isMaskBrush ? true : (span >= 4.0f));
                if (valid) {
                    const bool needPatch = (draftItem_.tool == Tool::Mosaic || draftItem_.tool == Tool::Blur);
                    if (needPatch) {
                        buildMaskPatch(draftItem_);
                    }
                    if (!needPatch || !draftItem_.maskImg.empty()) {
                        pushUndo();
                        items_.push_back(std::move(draftItem_));
                        selectedItem_ = static_cast<int>(items_.size()) - 1;
                        layoutSubBar();
                        if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
                    }
                }
            }
            draftItem_ = PresItem{};
            dirty_ = true;
            renderCanvas();
        }
        return 0;

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (tool_ == Tool::Spotlight) {
            spotlightRadius_ = std::clamp(spotlightRadius_ + (delta > 0 ? 18.0f : -18.0f), 70.0f, 380.0f);
            dirty_ = true;
            renderCanvas();
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return 0;
        }
        const bool selIsMag = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                               items_[selectedItem_].tool == Tool::Magnifier);
        if (tool_ == Tool::Magnifier || selIsMag) {
            float curZ = selIsMag ? items_[selectedItem_].zoom : activeZoom_;
            float nextZ = std::clamp(std::round((curZ + (delta > 0 ? 0.2f : -0.2f)) * 10.0f) * 0.1f, 1.5f, 4.0f);
            activeZoom_ = nextZ;
            if (selIsMag) {
                pushUndo();
                items_[selectedItem_].zoom = nextZ;
            }
            dirty_ = true;
            renderCanvas();
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return 0;
        }
        const bool selIsText = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                                items_[selectedItem_].tool == Tool::Text);
        if (tool_ == Tool::Text || textEditing_ || selIsText) {
            float curFs = selIsText ? items_[selectedItem_].fontSize : activeFontSize_;
            float nextFs = std::clamp(curFs + (delta > 0 ? 2.0f : -2.0f), 12.0f, 120.0f);
            activeFontSize_ = nextFs;
            if (selIsText) {
                pushUndo();
                items_[selectedItem_].fontSize = nextFs;
            }
            if (textEditing_) updateImePos();
            dirty_ = true;
            renderCanvas();
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return 0;
        }
        break;
    }

    case WM_CHAR:
        if (textEditing_) {
            wchar_t ch = static_cast<wchar_t>(wp);
            if (ch == VK_BACK) {
                if (!deleteActiveTextSelection() && textCaret_ > 0) {
                    size_t delLen = (textCaret_ >= 2 && textBuf_[textCaret_ - 1] >= 0xDC00 &&
                                     textBuf_[textCaret_ - 1] <= 0xDFFF) ? 2 : 1;
                    textBuf_.erase(textCaret_ - delLen, delLen);
                    textCaret_ -= delLen;
                    textAnchor_ = textCaret_;
                }
                textBlinkBase_ = GetTickCount64();
                updateImePos();
                dirty_ = true;
                renderCanvas();
            } else if (ch == VK_RETURN) {
                if ((GetKeyState(VK_CONTROL) & 0x8000) == 0) {
                    insertActiveText(L"\n");
                    updateImePos();
                    dirty_ = true;
                    renderCanvas();
                }
            } else if (ch == VK_TAB) {
                insertActiveText(L"    ");
                updateImePos();
                dirty_ = true;
                renderCanvas();
            } else if (ch >= 0x20) {
                insertActiveText(std::wstring(1, ch));
                updateImePos();
                dirty_ = true;
                renderCanvas();
            }
            return 0;
        }
        break;

    case WM_KEYDOWN: {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (textEditing_) {
            if (ctrl && wp == VK_RETURN) { commitTextEdit(true); return 0; }
            if (ctrl && wp == 'A') {
                textAnchor_ = 0;
                textCaret_ = textBuf_.size();
                textBlinkBase_ = GetTickCount64();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
            if (ctrl && (wp == 'C' || wp == 'X')) {
                size_t a = std::min(textAnchor_, textCaret_);
                size_t b = std::max(textAnchor_, textCaret_);
                if (b > a && b <= textBuf_.size()) {
                    copyTextToClipboard(hwnd, textBuf_.substr(a, b - a));
                    if (wp == 'X') {
                        deleteActiveTextSelection();
                        updateImePos();
                        dirty_ = true;
                        renderCanvas();
                    }
                }
                return 0;
            }
            if (ctrl && wp == 'V') {
                if (OpenClipboard(hwnd)) {
                    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
                        if (const auto* s = static_cast<const wchar_t*>(GlobalLock(h))) {
                            std::wstring paste;
                            for (const wchar_t* p = s; *p; ++p) {
                                if (*p != L'\r') paste.push_back(*p);
                            }
                            GlobalUnlock(h);
                            insertActiveText(paste);
                            updateImePos();
                            dirty_ = true;
                            renderCanvas();
                        }
                    }
                    CloseClipboard();
                }
                return 0;
            }
            if (wp == VK_LEFT) {
                if (!shift && textAnchor_ != textCaret_) {
                    textCaret_ = textAnchor_ = std::min(textAnchor_, textCaret_);
                } else if (textCaret_ > 0) {
                    --textCaret_;
                    if (textCaret_ > 0 && textBuf_[textCaret_] >= 0xDC00 && textBuf_[textCaret_] <= 0xDFFF) --textCaret_;
                    if (!shift) textAnchor_ = textCaret_;
                }
                textBlinkBase_ = GetTickCount64();
                updateImePos();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
            if (wp == VK_RIGHT) {
                if (!shift && textAnchor_ != textCaret_) {
                    textCaret_ = textAnchor_ = std::max(textAnchor_, textCaret_);
                } else if (textCaret_ < textBuf_.size()) {
                    textCaret_ += (textBuf_[textCaret_] >= 0xD800 && textBuf_[textCaret_] <= 0xDBFF && textCaret_ + 1 < textBuf_.size()) ? 2 : 1;
                    if (!shift) textAnchor_ = textCaret_;
                }
                textBlinkBase_ = GetTickCount64();
                updateImePos();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
            if (wp == VK_UP || wp == VK_DOWN) {
                if (auto layout = AnnotationDocument::createTextLayout(textBuf_.empty() ? L" " : textBuf_,
                                                                       activeFontSize_ * dpi_, activeBold_, activeItalic_, activeFontFamily_)) {
                    float cx = 0.0f, cy = 0.0f;
                    DWRITE_HIT_TEST_METRICS htm{};
                    UINT32 cur = static_cast<UINT32>(std::min(textCaret_, textBuf_.size()));
                    if (SUCCEEDED(layout->HitTestTextPosition(cur, FALSE, &cx, &cy, &htm))) {
                        float stepY = std::max(htm.height, activeFontSize_ * dpi_ * 1.15f);
                        float ty = cy + (wp == VK_UP ? -stepY * 0.6f : stepY * 1.4f);
                        BOOL isTrail = FALSE, isInside = FALSE;
                        DWRITE_HIT_TEST_METRICS h2{};
                        if (SUCCEEDED(layout->HitTestPoint(cx, std::max(0.0f, ty), &isTrail, &isInside, &h2))) {
                            size_t np = h2.textPosition + (isTrail ? h2.length : 0);
                            textCaret_ = std::min(np, textBuf_.size());
                            if (!shift) textAnchor_ = textCaret_;
                            textBlinkBase_ = GetTickCount64();
                            updateImePos();
                            dirty_ = true;
                            renderCanvas();
                        }
                    }
                }
                return 0;
            }
            if (wp == VK_HOME) {
                size_t nl = textBuf_.rfind(L'\n', textCaret_ > 0 ? textCaret_ - 1 : 0);
                textCaret_ = (nl == std::wstring::npos || textCaret_ == 0) ? 0 : (nl + 1);
                if (!shift) textAnchor_ = textCaret_;
                textBlinkBase_ = GetTickCount64();
                updateImePos();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
            if (wp == VK_END) {
                size_t nl = textBuf_.find(L'\n', textCaret_);
                textCaret_ = (nl == std::wstring::npos) ? textBuf_.size() : nl;
                if (!shift) textAnchor_ = textCaret_;
                textBlinkBase_ = GetTickCount64();
                updateImePos();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
            if (wp == VK_DELETE) {
                if (!deleteActiveTextSelection() && textCaret_ < textBuf_.size()) {
                    size_t delLen = (textBuf_[textCaret_] >= 0xD800 && textBuf_[textCaret_] <= 0xDBFF &&
                                     textCaret_ + 1 < textBuf_.size()) ? 2 : 1;
                    textBuf_.erase(textCaret_, delLen);
                }
                textBlinkBase_ = GetTickCount64();
                updateImePos();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
            return 0;
        }
        if ((wp == VK_DELETE || wp == VK_BACK) && selectedItem_ >= 0) {
            deleteSelectedItem();
            return 0;
        }
        if (wp == 'Z' && ctrl) { onMainButtonClick(MbUndo); return 0; }
        break;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT PresenterSession::handleBarMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;

    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        drawBar(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimerAnim) onAnimTick();
        return 0;

    case WM_HOTKEY:
        if (wp == kHkPresExit) {
            if (textEditing_) {
                commitTextEdit(true);
            } else if (selectedItem_ >= 0) {
                selectedItem_ = -1;
                layoutSubBar();
                dirty_ = true;
                renderCanvas();
            } else if (!clickThrough_ && tool_ == Tool::Spotlight) {
                tool_ = (prevTool_ == Tool::Spotlight) ? Tool::Laser : prevTool_;
                layoutSubBar();
                dirty_ = true;
                renderCanvas();
                if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
            } else {
                stop();
            }
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitMainButton(pt);
        if (hit != hoverMain_) {
            hoverMain_ = hit;
            hoverSub_ = -1;
            hoverOutline_ = -1;
            hoverSlider_ = false;
            hoverOutlineSlider_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            dirty_ = true;
            renderCanvas();
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        hoverMain_ = downMain_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        dirty_ = true;
        renderCanvas();
        return 0;

    case WM_LBUTTONDOWN:
        downMain_ = hitMainButton(POINT{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) });
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_LBUTTONUP: {
        if (GetCapture() == hwnd) ReleaseCapture();
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitMainButton(pt);
        int was = downMain_;
        downMain_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit >= 0 && hit == was) onMainButtonClick(hit);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT PresenterSession::handleSubBarMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;

    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        drawSubBar(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (draggingSlider_) {
            applySubSliderFromX(pt.x);
            return 0;
        }
        int hit = hitSubButton(pt);
        bool onSl = (hit < 0 && rectW(subSliderHit_) > 0 && PtInRect(&subSliderHit_, pt));
        if (hit != hoverSub_ || onSl != hoverSlider_) {
            hoverSub_ = hit;
            hoverSlider_ = onSl;
            hoverMain_ = -1;
            hoverOutline_ = -1;
            hoverOutlineSlider_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            dirty_ = true;
            renderCanvas();
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (!draggingSlider_) {
            hoverSub_ = downSub_ = -1;
            hoverSlider_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            dirty_ = true;
            renderCanvas();
        }
        return 0;

    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (rectW(subSliderHit_) > 0 && PtInRect(&subSliderHit_, pt)) {
            draggingSlider_ = true;
            sliderUndoPushed_ = false;
            SetCapture(hwnd);
            applySubSliderFromX(pt.x);
            return 0;
        }
        downSub_ = hitSubButton(pt);
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP: {
        if (GetCapture() == hwnd) ReleaseCapture();
        if (draggingSlider_) {
            draggingSlider_ = false;
            // 若拖动调节了已选中马赛克/模糊块的强度，松手时立即重新渲染遮挡块
            if (sliderUndoPushed_ && !textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
                auto& it = items_[selectedItem_];
                if (it.tool == Tool::Mosaic || it.tool == Tool::Blur) {
                    buildMaskPatch(it);
                    dirty_ = true;
                    renderCanvas();
                }
            }
            sliderUndoPushed_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitSubButton(pt);
        int was = downSub_;
        downSub_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit >= 0 && hit == was && hit < static_cast<int>(subBtns_.size())) {
            onSubButtonClick(subBtns_[hit].id);
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT PresenterSession::handleOutlineBarMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;

    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        drawOutlineBar(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (draggingOutlineSlider_) {
            applyOutlineSliderFromX(pt.x);
            return 0;
        }
        int hit = hitOutlineButton(pt);
        bool onSl = (hit < 0 && rectW(outlineSliderHit_) > 0 && PtInRect(&outlineSliderHit_, pt));
        if (hit != hoverOutline_ || onSl != hoverOutlineSlider_) {
            hoverOutline_ = hit;
            hoverOutlineSlider_ = onSl;
            hoverMain_ = -1;
            hoverSub_ = -1;
            hoverSlider_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            dirty_ = true;
            renderCanvas();
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (!draggingOutlineSlider_) {
            hoverOutline_ = downOutline_ = -1;
            hoverOutlineSlider_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            dirty_ = true;
            renderCanvas();
        }
        return 0;

    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (rectW(outlineSliderHit_) > 0 && PtInRect(&outlineSliderHit_, pt)) {
            draggingOutlineSlider_ = true;
            sliderUndoPushed_ = false;
            SetCapture(hwnd);
            applyOutlineSliderFromX(pt.x);
            return 0;
        }
        downOutline_ = hitOutlineButton(pt);
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP: {
        if (GetCapture() == hwnd) ReleaseCapture();
        if (draggingOutlineSlider_) {
            draggingOutlineSlider_ = false;
            sliderUndoPushed_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitOutlineButton(pt);
        int was = downOutline_;
        downOutline_ = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        if (hit >= 0 && hit == was && hit < static_cast<int>(outlineBtns_.size())) {
            onSubButtonClick(outlineBtns_[hit].id);
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace yg
