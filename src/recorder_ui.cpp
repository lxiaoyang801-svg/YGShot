#include "recorder_ui.h"
#include "wgc_capture.h"
#include "lang.h"
#include <shlobj.h>

namespace yg {

namespace {

constexpr wchar_t kRecSelClass[]     = L"YGShot_RecSelectOverlay";
constexpr wchar_t kRecFrameClass[]   = L"YGShot_RecFrameWindow";
constexpr wchar_t kRecBarClass[]     = L"YGShot_RecBarWindow";
constexpr wchar_t kRecSetClass[]     = L"YGShot_RecSettingsWindow";
constexpr wchar_t kModernMenuClass[]         = L"YGShot_ModernPopupMenu";
constexpr wchar_t kModernMenuNoShadowClass[] = L"YGShot_ModernPopupMenuNoShadow";
constexpr wchar_t kModernTipClass[]  = L"YGShot_ModernTooltip";
constexpr wchar_t kFloatToastClass[] = L"YGShot_FloatingToast";

constexpr UINT_PTR kTimerRecUi    = 1;
constexpr UINT_PTR kTimerToastEnd = 2;
constexpr UINT WM_REC_PRE_ESC     = WM_APP + 261;
constexpr UINT WM_REC_ZOOM_MARKED = WM_APP + 262;
constexpr UINT WM_REC_WGC_FALLBACK = WM_APP + 263;
constexpr UINT WM_REC_START_DONE  = WM_APP + 264; // 后台启动录制完成（wParam: 1=成功, 0=失败）

RecorderSession* gActivePreRecSession = nullptr;
std::atomic<int> gModernMenuOpenCount{ 0 };


RECT getMonitorLocalRectForPoint(POINT screenPt, const RECT& virtualBounds) {
    MONITORINFO mi{ sizeof(mi) };
    HMONITOR hMon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTONEAREST);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        return RECT{
            mi.rcMonitor.left - virtualBounds.left,
            mi.rcMonitor.top - virtualBounds.top,
            mi.rcMonitor.right - virtualBounds.left,
            mi.rcMonitor.bottom - virtualBounds.top
        };
    }
    return RECT{ 0, 0, rectW(virtualBounds), rectH(virtualBounds) };
}

bool ptInF(POINT pt, const D2D1_RECT_F& r) {
    return static_cast<float>(pt.x) >= r.left && static_cast<float>(pt.x) <= r.right &&
           static_cast<float>(pt.y) >= r.top && static_cast<float>(pt.y) <= r.bottom;
}

void configureSingleLineEllipsis(IDWriteTextFormat* fmt) {
    if (!fmt || !gfx().dwrite) return;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(gfx().dwrite->CreateEllipsisTrimmingSign(fmt, ellipsis.GetAddressOf())) && ellipsis) {
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        fmt->SetTrimming(&trim, ellipsis.Get());
    }
}

struct ModernMenuState {
    std::vector<std::wstring> items;
    int curIdx = -1;
    int hoverIdx = -1;
    int result = -1;
    bool done = false;
    bool darkTheme = true;
    float dpi = 1.0f;
    float padX = 0.0f;
    float padY = 0.0f;
    float rowH = 0.0f;
    int width = 0;
    int height = 0;
    HWND hwnd = nullptr;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1StrokeStyle> stroke;
    ComPtr<IDWriteTextFormat> fmt;

    int hitRow(int y) const {
        float fy = static_cast<float>(y) - padY;
        if (fy < 0.0f || rowH <= 0.0f) return -1;
        int idx = static_cast<int>(fy / rowH);
        if (idx < 0 || idx >= static_cast<int>(items.size())) return -1;
        return idx;
    }

    void render() {
        if (!hwnd || !gfx().init()) return;
        if (!rt) {
            D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties();
            D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(
                hwnd, D2D1::SizeU(static_cast<UINT32>(width), static_cast<UINT32>(height)));
            if (FAILED(gfx().d2d->CreateHwndRenderTarget(rp, hp, rt.ReleaseAndGetAddressOf()))) return;
            rt->SetDpi(96.0f, 96.0f);
        }
        const float d = dpi;
        const float W = static_cast<float>(width);
        const float H = static_cast<float>(height);
        ComPtr<ID2D1SolidColorBrush> br;
        if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(0xFFFFFF), br.GetAddressOf())) || !br) {
            rt.Reset();
            return;
        }
        auto col = [&](uint32_t rgb, float a = 1.0f) -> ID2D1SolidColorBrush* {
            br->SetColor(colorFromRGB(rgb, a));
            return br.Get();
        };

        const uint32_t bgRgb    = darkTheme ? 0x1E2028 : 0xFFFFFF;
        const uint32_t bdRgb    = darkTheme ? 0x334155 : 0xD8DEE9;
        const uint32_t hovBgRgb = darkTheme ? 0x2A2F3D : 0xF1F5F9;
        const uint32_t selBgRgb = darkTheme ? 0x1E3A5F : 0xEFF6FF;
        const uint32_t selFgRgb = darkTheme ? 0x38BDF8 : 0x2563EB;
        const uint32_t txtRgb   = darkTheme ? 0xE2E8F0 : 0x1E293B;

        rt->BeginDraw();
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->Clear(colorFromRGB(bgRgb));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), 9.0f * d, 9.0f * d),
                                 col(bdRgb), 1.0f * d);

        const float checkAreaW = 24.0f * d;
        for (int i = 0; i < static_cast<int>(items.size()); ++i) {
            D2D1_RECT_F rr = D2D1::RectF(padX, padY + i * rowH + 1.0f * d,
                                         W - padX, padY + (i + 1) * rowH - 1.0f * d);
            const bool isCur = (i == curIdx);
            const bool isHov = (i == hoverIdx);
            if (isCur) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(rr, 6.0f * d, 6.0f * d), col(selBgRgb));
            } else if (isHov) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(rr, 6.0f * d, 6.0f * d), col(hovBgRgb));
            }

            if (isCur) {
                float cx = rr.left + 12.0f * d;
                float cy = (rr.top + rr.bottom) * 0.5f;
                rt->DrawLine(D2D1::Point2F(cx - 4.0f * d, cy + 0.2f * d),
                             D2D1::Point2F(cx - 1.0f * d, cy + 3.4f * d), col(selFgRgb), 1.8f * d, stroke.Get());
                rt->DrawLine(D2D1::Point2F(cx - 1.0f * d, cy + 3.4f * d),
                             D2D1::Point2F(cx + 4.8f * d, cy - 3.2f * d), col(selFgRgb), 1.8f * d, stroke.Get());
            }

            D2D1_RECT_F tr = D2D1::RectF(rr.left + checkAreaW, rr.top, rr.right - 10.0f * d, rr.bottom);
            rt->DrawTextW(items[static_cast<size_t>(i)].c_str(),
                          static_cast<UINT32>(items[static_cast<size_t>(i)].size()),
                          fmt.Get(), tr, col(isCur ? selFgRgb : txtRgb));
        }

        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
            rt.Reset();
        }
    }
};

LRESULT CALLBACK modernMenuWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ModernMenuState* st = nullptr;
    if (msg == WM_NCCREATE) {
        st = static_cast<ModernMenuState*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<ModernMenuState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        st->render();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE) st->done = true;
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) { st->result = -1; st->done = true; return 0; }
        if (wp == VK_UP) {
            int n = static_cast<int>(st->items.size());
            if (n > 0) { st->hoverIdx = (st->hoverIdx <= 0) ? (n - 1) : (st->hoverIdx - 1); InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        if (wp == VK_DOWN) {
            int n = static_cast<int>(st->items.size());
            if (n > 0) { st->hoverIdx = (st->hoverIdx < 0 || st->hoverIdx + 1 >= n) ? 0 : (st->hoverIdx + 1); InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        if (wp == VK_RETURN) { st->result = (st->hoverIdx >= 0) ? st->hoverIdx : st->curIdx; st->done = true; return 0; }
        return 0;
    case WM_MOUSEMOVE: {
        int nh = st->hitRow(GET_Y_LPARAM(lp));
        if (nh != st->hoverIdx) { st->hoverIdx = nh; InvalidateRect(hwnd, nullptr, FALSE); }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (st->hoverIdx != -1) { st->hoverIdx = -1; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    case WM_LBUTTONUP: {
        int hit = st->hitRow(GET_Y_LPARAM(lp));
        if (hit >= 0) st->result = hit;
        st->done = true;
        return 0;
    }
    case WM_RBUTTONUP:
        st->result = -1;
        st->done = true;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 绘制平滑抗锯齿 Direct2D 矢量图标（严格遵循 AGENTS.md 第 9 条：0 GDI 毛刺）
void drawBarVectorIcon(ID2D1RenderTarget* rt, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* stroke,
                       float cx, float cy, int kind, uint32_t rgb, float d) {
    br->SetColor(colorFromRGB(rgb));
    const float sw = 1.65f * d;

    if (kind == 0) { // 拖拽 6 圆点
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; dx += 2) {
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + dx * 2.8f * d, cy + dy * 4.4f * d), 1.35f * d, 1.35f * d), br);
            }
        }
        return;
    }

    if (kind == 1) { // 系统声喇叭 + 双弧声波
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 6.8f * d, cy - 2.6f * d), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(cx - 3.4f * d, cy - 2.6f * d));
                sink->AddLine(D2D1::Point2F(cx + 0.8f * d, cy - 6.0f * d));
                sink->AddLine(D2D1::Point2F(cx + 0.8f * d, cy + 6.0f * d));
                sink->AddLine(D2D1::Point2F(cx - 3.4f * d, cy + 2.6f * d));
                sink->AddLine(D2D1::Point2F(cx - 6.8f * d, cy + 2.6f * d));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);

                sink->BeginFigure(D2D1::Point2F(cx + 3.4f * d, cy - 3.2f * d), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 3.4f * d, cy + 3.2f * d),
                             D2D1::SizeF(4.2f * d, 4.2f * d), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);

                sink->BeginFigure(D2D1::Point2F(cx + 5.6f * d, cy - 5.5f * d), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 5.6f * d, cy + 5.5f * d),
                             D2D1::SizeF(7.2f * d, 7.2f * d), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);

                sink->Close();
                rt->DrawGeometry(geo.Get(), br, sw, stroke);
            }
        }
        return;
    }

    if (kind == 2) { // 麦克风
        rt->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx - 3.0f * d, cy - 7.2f * d, cx + 3.0f * d, cy + 1.2f * d), 3.0f * d, 3.0f * d),
            br, sw, stroke);
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                sink->BeginFigure(D2D1::Point2F(cx - 5.6f * d, cy - 0.5f * d), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + 5.6f * d, cy - 0.5f * d),
                             D2D1::SizeF(5.6f * d, 5.6f * d), 0.0f, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                rt->DrawGeometry(geo.Get(), br, sw, stroke);
            }
        }
        rt->DrawLine(D2D1::Point2F(cx, cy + 5.0f * d), D2D1::Point2F(cx, cy + 7.6f * d), br, sw, stroke);
        rt->DrawLine(D2D1::Point2F(cx - 3.6f * d, cy + 7.6f * d), D2D1::Point2F(cx + 3.6f * d, cy + 7.6f * d), br, sw, stroke);
        return;
    }

    if (kind == 3) { // 摄像头（圆润镜头 + 底座）
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 1.2f * d), 6.0f * d, 6.0f * d), br, sw, stroke);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 1.2f * d), 2.3f * d, 2.3f * d), br, sw, stroke);
        rt->DrawLine(D2D1::Point2F(cx - 3.0f * d, cy + 4.8f * d), D2D1::Point2F(cx - 4.8f * d, cy + 7.4f * d), br, sw, stroke);
        rt->DrawLine(D2D1::Point2F(cx + 3.0f * d, cy + 4.8f * d), D2D1::Point2F(cx + 4.8f * d, cy + 7.4f * d), br, sw, stroke);
        rt->DrawLine(D2D1::Point2F(cx - 5.2f * d, cy + 7.4f * d), D2D1::Point2F(cx + 5.2f * d, cy + 7.4f * d), br, sw, stroke);
        return;
    }

    if (kind == 4) { // 精致 8 齿齿轮
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                constexpr int kTeeth = 8;
                constexpr double kTwoPi = 6.28318530717958647692;
                const float rInner = 5.1f * d;
                const float rOuter = 7.4f * d;
                bool started = false;
                for (int i = 0; i < kTeeth; ++i) {
                    double base = (static_cast<double>(i) / kTeeth) * kTwoPi;
                    double step = kTwoPi / kTeeth;
                    double a0 = base + step * 0.14;
                    double a1 = base + step * 0.28;
                    double a2 = base + step * 0.54;
                    double a3 = base + step * 0.68;
                    D2D1_POINT_2F p0{ cx + static_cast<float>(std::cos(a0) * rInner), cy + static_cast<float>(std::sin(a0) * rInner) };
                    D2D1_POINT_2F p1{ cx + static_cast<float>(std::cos(a1) * rOuter), cy + static_cast<float>(std::sin(a1) * rOuter) };
                    D2D1_POINT_2F p2{ cx + static_cast<float>(std::cos(a2) * rOuter), cy + static_cast<float>(std::sin(a2) * rOuter) };
                    D2D1_POINT_2F p3{ cx + static_cast<float>(std::cos(a3) * rInner), cy + static_cast<float>(std::sin(a3) * rInner) };
                    if (!started) { sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW); started = true; }
                    else { sink->AddLine(p0); }
                    sink->AddLine(p1);
                    sink->AddLine(p2);
                    sink->AddLine(p3);
                }
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->DrawGeometry(geo.Get(), br, 1.55f * d, stroke);
            }
        }
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.5f * d, 2.5f * d), br, 1.55f * d, stroke);
        return;
    }

    if (kind == 5) { // 精致圆头关闭 ✕
        float r = 5.2f * d;
        rt->DrawLine(D2D1::Point2F(cx - r, cy - r), D2D1::Point2F(cx + r, cy + r), br, 1.85f * d, stroke);
        rt->DrawLine(D2D1::Point2F(cx + r, cy - r), D2D1::Point2F(cx - r, cy + r), br, 1.85f * d, stroke);
        return;
    }

    if (kind == 6) { // 窗口跟随（圆角窗口 + 顶部栏 + 锁定聚焦点）
        D2D1_RECT_F wr = D2D1::RectF(cx - 7.5f * d, cy - 6.0f * d, cx + 7.5f * d, cy + 6.0f * d);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(wr, 2.2f * d, 2.2f * d), br, sw, stroke);
        rt->DrawLine(D2D1::Point2F(wr.left + 1.0f * d, wr.top + 3.6f * d),
                     D2D1::Point2F(wr.right - 1.0f * d, wr.top + 3.6f * d), br, 1.35f * d, stroke);
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 1.8f * d), 2.2f * d, 2.2f * d), br, 1.45f * d, stroke);
        return;
    }

    if (kind == 7 || kind == 8) { // 眼睛（7=睁眼，工具条入镜 / 8=加斜线，工具条不入镜）
        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(geo.GetAddressOf())) && geo) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(sink.GetAddressOf())) && sink) {
                const float hw = 7.3f * d;
                const float hh = 4.9f * d;
                sink->BeginFigure(D2D1::Point2F(cx - hw, cy), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                    D2D1::Point2F(cx, cy - hh * 2.0f), D2D1::Point2F(cx + hw, cy)));
                sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                    D2D1::Point2F(cx, cy + hh * 2.0f), D2D1::Point2F(cx - hw, cy)));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->DrawGeometry(geo.Get(), br, sw, stroke);
            }
        }
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 2.3f * d, 2.3f * d), br);
        if (kind == 8) {
            const float sx = 6.5f * d;
            const float sy = 6.1f * d;
            rt->DrawLine(D2D1::Point2F(cx - sx, cy + sy), D2D1::Point2F(cx + sx, cy - sy), br, 1.85f * d, stroke);
        }
        return;
    }

}

} // namespace

// ==================== 共享现代弹出菜单 / 悬浮 Tooltip / 界面内 Toast ====================

int showModernPopupMenu(HWND owner, POINT screenPt, const std::vector<std::wstring>& items,
                        int curIdx, float dpi, bool darkTheme, int minWidthPx, bool alignAbove,
                        bool excludeFromCapture) {
    if (items.empty() || !gfx().init()) return -1;
    const float d = std::max(1.0f, dpi);

    HINSTANCE hInst = owner ? reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(owner, GWLP_HINSTANCE)) : GetModuleHandleW(nullptr);
    // 防入镜模式下必须禁用 CS_DROPSHADOW：系统会为 CS_DROPSHADOW 另建独立的 SysShadow 窗口，
    // 该窗口不会继承菜单的 WDA_EXCLUDEFROMCAPTURE，会导致录像里菜单消失但残留一块黑阴影。
    const wchar_t* menuCls = excludeFromCapture ? kModernMenuNoShadowClass : kModernMenuClass;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = modernMenuWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.style = excludeFromCapture ? 0u : CS_DROPSHADOW;
    wc.lpszClassName = menuCls;
    RegisterClassExW(&wc);

    ModernMenuState st;
    st.items = items;
    st.curIdx = curIdx;
    st.hoverIdx = curIdx;
    st.darkTheme = darkTheme;
    st.dpi = d;
    st.padX = 6.0f * d;
    st.padY = 6.0f * d;
    st.rowH = 32.0f * d;

    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f * d, L"zh-CN", st.fmt.ReleaseAndGetAddressOf());
    if (st.fmt) {
        st.fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        configureSingleLineEllipsis(st.fmt.Get());
    }
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, st.stroke.ReleaseAndGetAddressOf());

    float maxTextW = 60.0f * d;
    if (st.fmt && gfx().dwrite) {
        for (const auto& s : items) {
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(gfx().dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()),
                                                         st.fmt.Get(), 1000.0f * d, st.rowH, layout.GetAddressOf())) && layout) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m))) {
                    if (m.widthIncludingTrailingWhitespace > maxTextW) maxTextW = m.widthIncludingTrailingWhitespace;
                }
            }
        }
    }
    int naturalW = static_cast<int>(std::lround(maxTextW + 52.0f * d));
    st.width = std::clamp(std::max(minWidthPx, naturalW), static_cast<int>(std::lround(96.0f * d)), static_cast<int>(std::lround(420.0f * d)));
    st.height = static_cast<int>(std::lround(st.padY * 2.0f + st.rowH * static_cast<float>(items.size())));

    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(screenPt, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& mon = mi.rcWork;

    int x = screenPt.x;
    int y = alignAbove ? (screenPt.y - st.height) : screenPt.y;
    if (x + st.width > mon.right - 6) x = mon.right - 6 - st.width;
    if (x < mon.left + 6) x = mon.left + 6;
    if (!alignAbove && y + st.height > mon.bottom - 6) {
        y = std::max<int>(mon.top + 6, screenPt.y - st.height - static_cast<int>(std::lround(38.0f * d)));
    }
    if (alignAbove && y < mon.top + 6) {
        y = std::min<int>(mon.bottom - 6 - st.height, screenPt.y + 4);
    }

    st.hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        menuCls, L"",
        WS_POPUP,
        x, y, st.width, st.height,
        owner, nullptr, hInst, &st);
    if (!st.hwnd) return -1;

    int corner = 2;
    DwmSetWindowAttribute(st.hwnd, 33, &corner, sizeof(corner));
    if (excludeFromCapture) {
        SetWindowDisplayAffinity(st.hwnd, 0x00000011u);
    }
    ShowWindow(st.hwnd, SW_SHOW);
    SetForegroundWindow(st.hwnd);
    InvalidateRect(st.hwnd, nullptr, FALSE);
    UpdateWindow(st.hwnd);
    if (excludeFromCapture) {
        // 等待 DWM 完成首次合成后再补设并读回校验，与 ModernTooltip / scroll_capture 保持一致
        DwmFlush();
        SetWindowDisplayAffinity(st.hwnd, 0x00000011u);
        DWORD curAff = 0;
        if (!GetWindowDisplayAffinity(st.hwnd, &curAff) || curAff != 0x00000011u) {
            SetWindowDisplayAffinity(st.hwnd, 0x00000011u);
        }
    }

    gModernMenuOpenCount.fetch_add(1);
    MSG msg{};
    while (!st.done) {
        BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm <= 0) {
            if (gm == 0) PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if ((msg.message == WM_LBUTTONDOWN || msg.message == WM_RBUTTONDOWN || msg.message == WM_NCLBUTTONDOWN) &&
            msg.hwnd != st.hwnd) {
            st.done = true;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (st.hwnd && !IsWindow(st.hwnd)) break;
    }
    gModernMenuOpenCount.fetch_sub(1);

    st.rt.Reset();
    st.stroke.Reset();
    st.fmt.Reset();
    if (st.hwnd && IsWindow(st.hwnd)) {
        DestroyWindow(st.hwnd);
        st.hwnd = nullptr;
    }
    return st.result;
}

LRESULT CALLBACK ModernTooltip::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ModernTooltip* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<ModernTooltip*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<ModernTooltip*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self && msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        self->render();
        EndPaint(hwnd, &ps);
        return 0;
    }
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void ModernTooltip::show(HINSTANCE hInst, POINT anchorScreenPt, const std::wstring& text, float dpi, bool preferAbove,
                         bool excludeFromCapture) {
    if (text.empty() || !gfx().init()) { hide(); return; }
    dpi_ = std::max(1.0f, dpi);
    text_ = text;

    if (!fmt_) {
        gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f * dpi_, L"zh-CN", fmt_.ReleaseAndGetAddressOf());
        if (fmt_) {
            fmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }

    float tw = 60.0f * dpi_;
    if (fmt_ && gfx().dwrite) {
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(gfx().dwrite->CreateTextLayout(text_.c_str(), static_cast<UINT32>(text_.size()),
                                                     fmt_.Get(), 500.0f * dpi_, 30.0f * dpi_, layout.GetAddressOf())) && layout) {
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(layout->GetMetrics(&m))) tw = m.widthIncludingTrailingWhitespace;
        }
    }
    int nw = std::clamp(static_cast<int>(std::lround(tw + 20.0f * dpi_)), static_cast<int>(std::lround(44.0f * dpi_)), static_cast<int>(std::lround(360.0f * dpi_)));
    int nh = static_cast<int>(std::lround(28.0f * dpi_));

    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(anchorScreenPt, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& mon = mi.rcWork;
    int x = anchorScreenPt.x - nw / 2;
    int y = preferAbove ? (anchorScreenPt.y - nh - static_cast<int>(std::lround(8.0f * dpi_)))
                        : (anchorScreenPt.y + static_cast<int>(std::lround(8.0f * dpi_)));
    if (x < mon.left + 6) x = mon.left + 6;
    if (x + nw > mon.right - 6) x = mon.right - 6 - nw;
    if (preferAbove && y < mon.top + 6) y = anchorScreenPt.y + static_cast<int>(std::lround(42.0f * dpi_));
    if (!preferAbove && y + nh > mon.bottom - 6) y = anchorScreenPt.y - nh - static_cast<int>(std::lround(8.0f * dpi_));

    if (!hwnd_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst ? hInst : GetModuleHandleW(nullptr);
        wc.lpszClassName = kModernTipClass;
        RegisterClassExW(&wc);
        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kModernTipClass, L"", WS_POPUP,
            x, y, nw, nh, nullptr, nullptr, wc.hInstance, this);
        if (hwnd_) {
            int corner = 2;
            DwmSetWindowAttribute(hwnd_, 33, &corner, sizeof(corner));
        }
    }
    if (!hwnd_) return;

    if (width_ != nw || height_ != nh) {
        width_ = nw;
        height_ = nh;
        rt_.Reset();
    }
    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, nw, nh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    // 排除标记须在窗口完成首次合成后才可靠，故显示后 DwmFlush 再设一次（同 scroll_capture 的既有做法）。
    DwmFlush();
    SetWindowDisplayAffinity(hwnd_, excludeFromCapture ? 0x00000011u : 0x00000000u);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void ModernTooltip::hide() {
    // SW_HIDE 之后再 SWP_SHOWWINDOW，WDA_EXCLUDEFROMCAPTURE 会失效，录像里留下纯黑矩形（已用 DXGI 探针实测）。
    // 因此不再真正隐藏，改为移出屏幕并保持窗口可见，排除标记不会丢。
    if (hwnd_ && IsWindowVisible(hwnd_)) {
        SetWindowPos(hwnd_, HWND_TOPMOST, -32000, -32000, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

void ModernTooltip::destroy() {
    rt_.Reset();
    fmt_.Reset();
    if (hwnd_) {
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
}

void ModernTooltip::render() {
    if (!hwnd_ || width_ <= 0 || height_ <= 0 || !gfx().init()) return;
    if (!rt_) {
        D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties();
        D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(
            hwnd_, D2D1::SizeU(static_cast<UINT32>(width_), static_cast<UINT32>(height_)));
        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rp, hp, rt_.ReleaseAndGetAddressOf()))) return;
        rt_->SetDpi(96.0f, 96.0f);
    }
    const float d = dpi_;
    const float W = static_cast<float>(width_);
    const float H = static_cast<float>(height_);
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt_->CreateSolidColorBrush(colorFromRGB(0xF1F5F9), br.GetAddressOf())) || !br) {
        rt_.Reset();
        return;
    }
    rt_->BeginDraw();
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->Clear(colorFromRGB(0x111318));
    br->SetColor(colorFromRGB(0x334155));
    rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), 6.0f * d, 6.0f * d), br.Get(), 1.0f * d);
    br->SetColor(colorFromRGB(0xF1F5F9));
    if (fmt_) {
        rt_->DrawTextW(text_.c_str(), static_cast<UINT32>(text_.size()), fmt_.Get(), D2D1::RectF(4.0f * d, 0.0f, W - 4.0f * d, H), br.Get());
    }
    if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) rt_.Reset();
}

LRESULT CALLBACK FloatingToast::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    FloatingToast* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<FloatingToast*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<FloatingToast*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) {
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->render();
            EndPaint(hwnd, &ps);
            return 0;
        }
        if (msg == WM_TIMER && wp == kTimerToastEnd) {
            self->hide();
            return 0;
        }
    }
    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void FloatingToast::show(HINSTANCE hInst, POINT centerAnchorScreenPt, const std::wstring& text, float dpi,
                         UINT durationMs, const RECT* avoidRect, bool excludeFromCapture) {
    hide();
    if (text.empty() || !gfx().init()) return;
    dpi_ = std::max(1.0f, dpi);
    text_ = text;

    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f * dpi_, L"zh-CN", fmt_.ReleaseAndGetAddressOf());
    if (fmt_) {
        fmt_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmt_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    float tw = 120.0f * dpi_;
    if (fmt_ && gfx().dwrite) {
        ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(gfx().dwrite->CreateTextLayout(text_.c_str(), static_cast<UINT32>(text_.size()),
                                                     fmt_.Get(), 600.0f * dpi_, 34.0f * dpi_, layout.GetAddressOf())) && layout) {
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(layout->GetMetrics(&m))) tw = m.widthIncludingTrailingWhitespace;
        }
    }
    const int nw = std::clamp(static_cast<int>(std::lround(tw + 32.0f * dpi_)), static_cast<int>(std::lround(110.0f * dpi_)), static_cast<int>(std::lround(520.0f * dpi_)));
    const int nh = static_cast<int>(std::lround(36.0f * dpi_));

    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint(centerAnchorScreenPt, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& mon = mi.rcWork;
    int x = std::clamp<int>(centerAnchorScreenPt.x - nw / 2, mon.left + 8, mon.right - 8 - nw);
    int y = std::clamp<int>(centerAnchorScreenPt.y - nh - static_cast<int>(std::lround(12.0f * dpi_)), mon.top + 8, mon.bottom - 8 - nh);

    // 需要避开录制区域时：优先整体挪到其下方或上方（区域录制时连 GDI/老系统也 0 入镜）；
    // 若上下都放不下（如全屏录制），仅在 excludeFromCapture=true 且系统支持 WDA_EXCLUDEFROMCAPTURE 时才留在录区内以防入镜模式显示。
    bool overlapsAvoid = false;
    if (avoidRect) {
        RECT self{ x, y, x + nw, y + nh };
        RECT inter{};
        if (IntersectRect(&inter, &self, avoidRect)) {
            const int gap = static_cast<int>(std::lround(12.0f * dpi_));
            const int downY = avoidRect->bottom + gap;
            const int upY = avoidRect->top - nh - gap;
            if (downY + nh <= mon.bottom - 8) {
                y = downY;
            } else if (upY >= mon.top + 8) {
                y = upY;
            } else {
                overlapsAvoid = true;
                if (!excludeFromCapture) return;
            }
        }
    }

    if (!hwnd_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst ? hInst : GetModuleHandleW(nullptr);
        wc.lpszClassName = kFloatToastClass;
        RegisterClassExW(&wc);

        // 常驻复用的屏外预热窗口（同 ModernTooltip 已用 DXGI 探针实测验证的模式）：
        // 先在屏外 (-32000, -32000) 显示并 DwmFlush 完成首次合成，再挂 WDA_EXCLUDEFROMCAPTURE，
        // 彻底避免“新建瞬间闪入录像”或“SW_HIDE 后重显留纯黑方块”。
        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kFloatToastClass, L"", WS_POPUP | WS_VISIBLE,
            -32000, -32000, nw, nh, nullptr, nullptr, wc.hInstance, this);
        if (!hwnd_) return;
        int corner = 2;
        DwmSetWindowAttribute(hwnd_, 33, &corner, sizeof(corner));
        DwmFlush();
    }

    const DWORD wantAff = excludeFromCapture ? 0x00000011u : 0x00000000u;
    SetWindowDisplayAffinity(hwnd_, wantAff);
    if (excludeFromCapture) {
        DWORD curAff = 0;
        if (!GetWindowDisplayAffinity(hwnd_, &curAff) || curAff != 0x00000011u) {
            DwmFlush();
            SetWindowDisplayAffinity(hwnd_, 0x00000011u);
            curAff = 0;
            GetWindowDisplayAffinity(hwnd_, &curAff);
        }
        // 极老 Win10 (<2004) 等不支持 0x11 的环境且与录制区重叠：保持在屏外不弹，绝不污染录像
        if (overlapsAvoid && curAff != 0x00000011u) {
            return;
        }
    }

    if (width_ != nw || height_ != nh) {
        width_ = nw;
        height_ = nh;
        rt_.Reset();
    }
    SetWindowPos(hwnd_, HWND_TOPMOST, x, y, width_, height_, SWP_NOACTIVATE);
    SetTimer(hwnd_, kTimerToastEnd, durationMs, nullptr);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void FloatingToast::hide() {
    // 不做 SW_HIDE / DestroyWindow，改移回屏外保持窗口可见，使 WDA_EXCLUDEFROMCAPTURE 标记永久保活
    if (hwnd_) {
        KillTimer(hwnd_, kTimerToastEnd);
        if (IsWindowVisible(hwnd_)) {
            SetWindowPos(hwnd_, HWND_TOPMOST, -32000, -32000, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
}

void FloatingToast::close() {
    rt_.Reset();
    fmt_.Reset();
    if (hwnd_) {
        KillTimer(hwnd_, kTimerToastEnd);
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
}

void FloatingToast::render() {
    if (!hwnd_ || width_ <= 0 || height_ <= 0 || !gfx().init()) return;
    if (!rt_) {
        D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties();
        D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(
            hwnd_, D2D1::SizeU(static_cast<UINT32>(width_), static_cast<UINT32>(height_)));
        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rp, hp, rt_.ReleaseAndGetAddressOf()))) return;
        rt_->SetDpi(96.0f, 96.0f);
    }
    const float d = dpi_;
    const float W = static_cast<float>(width_);
    const float H = static_cast<float>(height_);
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt_->CreateSolidColorBrush(colorFromRGB(0xFBBF24), br.GetAddressOf())) || !br) {
        rt_.Reset();
        return;
    }
    rt_->BeginDraw();
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->Clear(colorFromRGB(0x181A20));
    br->SetColor(colorFromRGB(0x38BDF8, 0.75f));
    rt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.75f, 0.75f, W - 0.75f, H - 0.75f), 8.0f * d, 8.0f * d), br.Get(), 1.2f * d);
    br->SetColor(colorFromRGB(0xF8FAFC));
    if (fmt_) {
        rt_->DrawTextW(text_.c_str(), static_cast<UINT32>(text_.size()), fmt_.Get(), D2D1::RectF(8.0f * d, 0.0f, W - 8.0f * d, H), br.Get());
    }
    if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) rt_.Reset();
}

// ==================== RecorderSession 入口与生命周期 ====================

bool RecorderSession::open(HINSTANCE hInst, HWND ownerMsgHwnd, const AppSettings& settings, RecorderSessionCallbacks cb) {
    if (open_) {
        if (barHwnd_) SetWindowPos(barHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return true;
    }
    if (!gfx().init()) {
        if (cb.onNotify) cb.onNotify(kAppName, tr(StrId::ErrInitD2D));
        return false;
    }

    hInst_ = hInst;
    ownerMsgHwnd_ = ownerMsgHwnd;
    settings_ = settings;
    if (settings_.recSaveDir.empty()) settings_.recSaveDir = getDefaultRecordSaveDir();
    cb_ = std::move(cb);

    POINT pt{};
    GetCursorPos(&pt);
    dpi_ = getDpiScaleForPoint(pt);
    framePad_ = std::max(8, px(8.0f));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = hInst_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = selectWndProc;
    wc.lpszClassName = kRecSelClass;
    wc.style = CS_DBLCLKS;
    RegisterClassExW(&wc);

    wc.lpfnWndProc = frameWndProc;
    wc.lpszClassName = kRecFrameClass;
    wc.style = CS_DBLCLKS;
    RegisterClassExW(&wc);

    wc.lpfnWndProc = barWndProc;
    wc.lpszClassName = kRecBarClass;
    wc.style = 0;
    RegisterClassExW(&wc);

    wc.lpfnWndProc = settingsWndProc;
    wc.lpszClassName = kRecSetClass;
    wc.style = 0;
    RegisterClassExW(&wc);

    open_ = true;
    barMovedManually_ = false;
    hoverBtn_ = downBtn_ = -1;
    dragHandle_ = -1;

    // 复刻截图/SnowAir 体验：冻结屏幕快照 + 智能窗口吸附 + 自由框选
    if (!beginAreaSelection()) {
        auto notify = cb_.onNotify;
        close();
        if (notify) notify(kAppName, tr(StrId::ErrCaptureScreen));
        return false;
    }
    return true;
}

void RecorderSession::toggleStartStop() {
    if (!open_) return;
    if (starting_.load()) {
        // 启动中再次点击/按热键：立刻取消正在进行的启动（由 onStartFinished 收口清 starting_）
        recorder_.cancelStart();
        return;
    }
    if (selectHwnd_) { close(); return; }
    if (recorder_.isRecording()) stopRecordingAndFinish();
    else startRecording();
}

void RecorderSession::close(bool preserveIfRecording) {
    if (!open_ && !selectHwnd_ && !frameHwnd_ && !barHwnd_ && !setHwnd_) return;
    open_ = false;

    // 用户按 ✕ / Esc 想「立刻」关掉工具条：先把窗口销毁（视觉上瞬间消失），
    // 再去等后台启动线程落地。之前是先 join 再拆窗，启动中关窗会明显卡住 0.5~9 秒。
    // 安全前提：两个窗口只是 HWND，启动线程只拿它的拷贝做 PostMessage（窗已销毁时投递无效返回）；
    // this 与 recorder_ 都还活着，线程不会踩到失效对象。
    if (startThread_.joinable() && starting_.load()) {
        recorder_.cancelStart(); // 立即唤醒后台启动与采集等待，避免 join() 长时间阻塞 UI 线程
        removePreRecEscHook();
        tooltip_.destroy();
        toast_.close();
        closeAreaSelection();
        closeSettingsDialog();
        cameraWin_.close();
        barRt_.Reset();
        roundStroke_.Reset();
        fmtBarText_.Reset();
        releaseFrameRenderResources();
        if (barHwnd_) {
            KillTimer(barHwnd_, kTimerRecUi);
            HWND h = barHwnd_;
            barHwnd_ = nullptr;
            DestroyWindow(h);
        }
        if (frameHwnd_) {
            HWND h = frameHwnd_;
            frameHwnd_ = nullptr;
            DestroyWindow(h);
        }
        // 窗口已经没了，用户看不到任何「不动」的东西；这里再等后台线程收尾。
        startThread_.join();
        starting_.store(false);
        recorder_.abort();
        if (cb_.onClosed) {
            auto fn = std::move(cb_.onClosed);
            cb_ = {};
            fn();
        }
        return;
    }

    removePreRecEscHook();
    tooltip_.destroy();
    toast_.close();
    closeAreaSelection();
    closeSettingsDialog();
    cameraWin_.close();

    // 启动线程已跑完（starting_ 为 false）时这里只是回收线程句柄，不会阻塞；
    // 启动中的情况已在上面「先拆窗再等」的分支里处理过。
    if (startThread_.joinable()) {
        startThread_.join();
        starting_.store(false);
    }

    if (recorder_.isRecording()) {
        if (preserveIfRecording) {
            // 程序退出或系统注销时：正常封包并抢救保存到 Recordings 目录，绝不静默丢弃正在录制的内容
            RecordedSessionResult res = recorder_.stop();
            if (res.ok && !res.tempMp4Path.empty() &&
                GetFileAttributesW(res.tempMp4Path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                std::wstring dir = settings_.recSaveDir.empty() ? getDefaultRecordSaveDir() : settings_.recSaveDir;
                SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
                if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
                SYSTEMTIME st{};
                GetLocalTime(&st);
                wchar_t name[96]{};
                swprintf_s(name, L"YGShot_autosave_%04u%02u%02u_%02u%02u%02u.mp4",
                           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                std::wstring target = dir + name;
                if (!MoveFileExW(res.tempMp4Path.c_str(), target.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING)) {
                    CopyFileW(res.tempMp4Path.c_str(), target.c_str(), FALSE);
                }
            }
            if (!res.tempCamMp4Path.empty()) DeleteFileW(res.tempCamMp4Path.c_str());
        } else {
            recorder_.abort();
        }
    }

    // 兜底：无论走哪条收尾路径，都保证低级输入钩子已归还（幂等，没装过就直通）
    recorder_.detachInputHooks();

    barRt_.Reset();
    roundStroke_.Reset();
    fmtBarText_.Reset();
    releaseFrameRenderResources();

    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerRecUi);
        HWND h = barHwnd_;
        barHwnd_ = nullptr;
        DestroyWindow(h);
    }
    if (frameHwnd_) {
        HWND h = frameHwnd_;
        frameHwnd_ = nullptr;
        DestroyWindow(h);
    }

    if (cb_.onClosed) {
        auto fn = std::move(cb_.onClosed);
        cb_ = {};
        fn();
    }
}

void RecorderSession::showBarToast(const std::wstring& msg) {
    POINT anchor{};
    if (barHwnd_) {
        RECT wr{};
        GetWindowRect(barHwnd_, &wr);
        anchor = POINT{ (wr.left + wr.right) / 2, wr.top };
    } else {
        GetCursorPos(&anchor);
    }
    // 录制中且用户未选择「显示工具条」：优先避让到录制区域外；
    // 若全屏录制上下都放不下，则启用常驻屏外预热窗 + WDA_EXCLUDEFROMCAPTURE，屏幕可见且录像无痕。
    const bool excludeToast = (recorder_.isRecording() || starting_.load()) && !settings_.recBarInCapture;
    toast_.show(hInst_, anchor, msg, dpi_, 2200, excludeToast ? &recRc_ : nullptr, excludeToast);
}

void RecorderSession::updateBarTooltip(int btnIdx) {
    if (!barHwnd_ || btnIdx < 0 || btnIdx >= TbCount || btnIdx == TbTimer) {
        tooltip_.hide();
        return;
    }
    const bool isRec = recorder_.isRecording();
    const bool isPause = recorder_.isPaused();
    const wchar_t* tip = nullptr;
    switch (btnIdx) {
    case TbDrag:         tip = tr(StrId::TipRecDrag); break;
    case TbRecStop:      tip = tr(isRec ? StrId::TipRecStop : StrId::TipRecStart); break;
    case TbPause:        tip = isRec ? tr(isPause ? StrId::TipRecResume : StrId::TipRecPause) : tr(StrId::TipRecPause); break;
    case TbFormat:       tip = tr(StrId::TipRecFormat); break;
    case TbBarCapture:   tip = tr(StrId::TipRecBarCapture); break;
    case TbWindowFollow: tip = tr(StrId::TipRecWindowFollow); break;
    case TbSysAudio:     tip = tr(StrId::TipRecSysAudio); break;
    case TbMicAudio:     tip = tr(StrId::TipRecMicAudio); break;
    case TbCamera:       tip = tr(StrId::TipRecCamera); break;
    case TbSettings:     tip = tr(StrId::TipRecSettings); break;
    case TbClose:        tip = tr(isRec ? StrId::TipRecStop : StrId::TipRecClose); break;
    default: break;
    }
    if (!tip || !tip[0]) { tooltip_.hide(); return; }
    D2D1_RECT_F r = barButtonRectF(btnIdx);
    POINT pt{ static_cast<LONG>((r.left + r.right) * 0.5f), static_cast<LONG>(r.top) };
    ClientToScreen(barHwnd_, &pt);
    // 录制中且工具条不入镜：提示同样排除出捕获（每次显示补设一次，见 ModernTooltip::show）
    tooltip_.show(hInst_, pt, tip, dpi_, true, (isRec || starting_.load()) && !settings_.recBarInCapture);
}

// ==================== 阶段 0：复刻截图（不启用智能选区）稳重顶层窗口吸附 + 自由框选 ====================

bool RecorderSession::beginAreaSelection() {
    closeAreaSelection();
    if (!captureVirtualScreen(virtualBounds_, selBgImg_, true) || selBgImg_.empty()) {
        return false;
    }
    const int vw = rectW(virtualBounds_);
    const int vh = rectH(virtualBounds_);
    selTopWindows_ = enumerateTopWindows(virtualBounds_, { selectHwnd_ });

    selDragging_ = false;
    selMovedEnough_ = false;
    selCurRect_ = {};
    selHasHover_ = false;
    selHoverChain_.clear();
    selHoverIdx_ = 0;
    selHoverLockWin_ = nullptr;
    selHoverManual_ = false;

    selectHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kRecSelClass, L"YGShot Select Record Area",
        WS_POPUP | WS_VISIBLE,
        virtualBounds_.left, virtualBounds_.top, vw, vh,
        nullptr, nullptr, hInst_, this);
    if (!selectHwnd_) return false;

    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f * dpi_, L"zh-CN", fmtSelHint_.ReleaseAndGetAddressOf());
    if (fmtSelHint_) {
        fmtSelHint_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmtSelHint_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        configureSingleLineEllipsis(fmtSelHint_.Get());
    }

    POINT cur{};
    GetCursorPos(&cur);
    selMousePt_ = POINT{ cur.x - virtualBounds_.left, cur.y - virtualBounds_.top };
    updateSelectHover(selMousePt_);

    SetForegroundWindow(selectHwnd_);
    SetFocus(selectHwnd_);
    InvalidateRect(selectHwnd_, nullptr, FALSE);
    return true;
}

void RecorderSession::closeAreaSelection() {
    selBrush_.Reset();
    selBgBmp_.Reset();
    selRt_.Reset();
    fmtSelHint_.Reset();
    selBgImg_.reset();
    selTopWindows_.clear();
    selDragging_ = false;
    selHasHover_ = false;
    if (selectHwnd_) {
        HWND h = selectHwnd_;
        selectHwnd_ = nullptr;
        DestroyWindow(h);
    }
}

void RecorderSession::updateSelectHover(POINT localPt) {
    selMousePt_ = localPt;
    if (selDragging_) return;
    // 1:1 对齐 overlay.cpp 关闭智能选区逻辑：整窗吸附 + 当前显示器 + 整个虚拟桌面三级链（完全重合的层级只留一级）
    const WindowCandidate* hit = nullptr;
    for (const auto& w : selTopWindows_) {
        if (PtInRect(&w.rect, localPt) && rectW(w.rect) >= 64 && rectH(w.rect) >= 64) {
            hit = &w;
            break;
        }
    }
    // 用户已用滚轮 / Tab 手动选定层级：鼠标仍停在同一窗口（或仍在桌面）时保持该层级，不被轻微移动打回第一级
    if (selHoverManual_ && (hit ? hit->hwnd : nullptr) == selHoverLockWin_) return;

    selHoverLockWin_ = hit ? hit->hwnd : nullptr;
    selHoverManual_ = false;
    selHoverIdx_ = 0;

    POINT screenPt{ localPt.x + virtualBounds_.left, localPt.y + virtualBounds_.top };
    const RECT monLocal = getMonitorLocalRectForPoint(screenPt, virtualBounds_);
    const RECT deskLocal{ 0, 0, rectW(virtualBounds_), rectH(virtualBounds_) };

    auto sameRect = [](const RECT& a, const RECT& b) {
        return std::abs(a.left - b.left) <= 2 && std::abs(a.top - b.top) <= 2 &&
               std::abs(a.right - b.right) <= 2 && std::abs(a.bottom - b.bottom) <= 2;
    };

    selHoverChain_.clear();
    if (hit) selHoverChain_.push_back(hit->rect);
    if (selHoverChain_.empty() || !sameRect(selHoverChain_.back(), monLocal)) selHoverChain_.push_back(monLocal);
    if (!sameRect(selHoverChain_.back(), deskLocal)) selHoverChain_.push_back(deskLocal);

    selHoverRect_ = selHoverChain_[0];
    selHoverHwnd_ = hit ? hit->hwnd : nullptr;
    selHasHover_ = (rectW(selHoverRect_) > 0 && rectH(selHoverRect_) > 0);
}

void RecorderSession::cycleSelectHoverLevel(int step) {
    if (selDragging_ || selHoverChain_.size() <= 1) return;
    int next = std::clamp(selHoverIdx_ + step, 0, static_cast<int>(selHoverChain_.size()) - 1);
    if (next == selHoverIdx_) return;
    selHoverIdx_ = next;
    selHoverManual_ = true;
    selHoverRect_ = selHoverChain_[static_cast<size_t>(next)];
    // 只有回到最细的窗口级才带窗口句柄；显示器 / 虚拟桌面级一律按区域录制
    selHoverHwnd_ = (next == 0) ? selHoverLockWin_ : nullptr;
    InvalidateRect(selectHwnd_, nullptr, FALSE);
}

void RecorderSession::drawSelectionD2D() {
    if (!selectHwnd_ || !gfx().init() || selBgImg_.empty()) return;
    const int vw = rectW(virtualBounds_);
    const int vh = rectH(virtualBounds_);
    if (vw <= 0 || vh <= 0) return;

    if (!selRt_) {
        D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties();
        D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(
            selectHwnd_, D2D1::SizeU(static_cast<UINT32>(vw), static_cast<UINT32>(vh)));
        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rp, hp, selRt_.ReleaseAndGetAddressOf()))) return;
        selRt_->SetDpi(96.0f, 96.0f);
        selBrush_.Reset();
    }
    if (!selBgBmp_) {
        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        selRt_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(selBgImg_.width), static_cast<UINT32>(selBgImg_.height)),
                             selBgImg_.pixels.data(), static_cast<UINT32>(selBgImg_.stride()), bp, selBgBmp_.ReleaseAndGetAddressOf());
    }
    if (!selBgBmp_) return;
    if (!selBrush_) {
        if (FAILED(selRt_->CreateSolidColorBrush(colorFromRGB(0xFFFFFF), selBrush_.ReleaseAndGetAddressOf())) || !selBrush_) return;
    }

    const float d = dpi_;
    const float W = static_cast<float>(vw);
    const float H = static_cast<float>(vh);

    auto col = [&](uint32_t rgb, float a = 1.0f) -> ID2D1SolidColorBrush* {
        selBrush_->SetColor(colorFromRGB(rgb, a));
        return selBrush_.Get();
    };

    selRt_->BeginDraw();
    selRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    // 1) 冻结桌面原图 + 统一暗遮罩
    selRt_->DrawBitmap(selBgBmp_.Get(), D2D1::RectF(0.0f, 0.0f, W, H));

    RECT activeRc{};
    bool hasActive = false;
    if (selDragging_ && selMovedEnough_ && rectW(selCurRect_) > 4 && rectH(selCurRect_) > 4) {
        activeRc = selCurRect_;
        hasActive = true;
    } else if (selHasHover_) {
        // 未移动超过拖拽阈值前始终保留高亮顶层窗口/全屏，绝不出现全灰无框闪烁
        activeRc = selHoverRect_;
        hasActive = true;
    }

    if (hasActive) {
        D2D1_RECT_F hr = D2D1::RectF(static_cast<float>(activeRc.left), static_cast<float>(activeRc.top),
                                     static_cast<float>(activeRc.right), static_cast<float>(activeRc.bottom));
        // 四周暗遮罩，精准挖空高亮选区（与截图 100% 一致）
        auto maskBr = col(0x000000, 0.45f);
        selRt_->FillRectangle(D2D1::RectF(0.0f, 0.0f, W, hr.top), maskBr);
        selRt_->FillRectangle(D2D1::RectF(0.0f, hr.bottom, W, H), maskBr);
        selRt_->FillRectangle(D2D1::RectF(0.0f, hr.top, hr.left, hr.bottom), maskBr);
        selRt_->FillRectangle(D2D1::RectF(hr.right, hr.top, W, hr.bottom), maskBr);

        // 选区青蓝边框
        selRt_->DrawRectangle(hr, col(0x38BDF8), 2.0f * d);

        // 实时尺寸胶囊（贴在选区左上上方，绝不溢出顶边）
        wchar_t szBuf[64]{};
        swprintf_s(szBuf, L"%d × %d", rectW(activeRc), rectH(activeRc));
        float capW = 94.0f * d;
        float capH = 26.0f * d;
        float cx = std::clamp(hr.left, 8.0f * d, W - capW - 8.0f * d);
        float cy = (hr.top >= capH + 10.0f * d) ? (hr.top - capH - 6.0f * d) : (hr.top + 8.0f * d);
        D2D1_RECT_F capRc = D2D1::RectF(cx, cy, cx + capW, cy + capH);
        selRt_->FillRoundedRectangle(D2D1::RoundedRect(capRc, 6.0f * d, 6.0f * d), col(0x181A20, 0.92f));
        selRt_->DrawRoundedRectangle(D2D1::RoundedRect(capRc, 6.0f * d, 6.0f * d), col(0x38BDF8, 0.65f), 1.0f * d);
        if (fmtSelHint_) {
            selRt_->DrawTextW(szBuf, static_cast<UINT32>(wcslen(szBuf)), fmtSelHint_.Get(), capRc, col(0xF8FAFC));
        }
    } else {
        selRt_->FillRectangle(D2D1::RectF(0.0f, 0.0f, W, H), col(0x000000, 0.42f));
    }

    // 2) 未拖拽时绘制十字准星引导线 + 主屏顶部简洁深色操作提示条
    if (!selDragging_) {
        float mx = static_cast<float>(selMousePt_.x);
        float my = static_cast<float>(selMousePt_.y);
        selRt_->DrawLine(D2D1::Point2F(0.0f, my), D2D1::Point2F(W, my), col(0x38BDF8, 0.35f), 1.0f);
        selRt_->DrawLine(D2D1::Point2F(mx, 0.0f), D2D1::Point2F(mx, H), col(0x38BDF8, 0.35f), 1.0f);

        POINT cur{};
        GetCursorPos(&cur);
        MONITORINFO mi{ sizeof(mi) };
        GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST), &mi);
        float monCx = static_cast<float>((mi.rcWork.left + mi.rcWork.right) / 2 - virtualBounds_.left);
        float monTop = static_cast<float>(mi.rcWork.top - virtualBounds_.top);
        const wchar_t* hint = tr(StrId::RecSelectOverlayHint);
        float textW = 360.0f * d;
        if (fmtSelHint_ && gfx().dwrite) {
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(gfx().dwrite->CreateTextLayout(hint, static_cast<UINT32>(wcslen(hint)),
                                                         fmtSelHint_.Get(), 1600.0f * d, 34.0f * d, layout.GetAddressOf())) && layout) {
                DWRITE_TEXT_METRICS m{};
                if (SUCCEEDED(layout->GetMetrics(&m))) textW = m.widthIncludingTrailingWhitespace;
            }
        }
        float maxW = std::max(240.0f * d, static_cast<float>(rectW(mi.rcWork)) - 48.0f * d);
        float hw = std::min(maxW, textW + 36.0f * d);
        float hh = 34.0f * d;
        D2D1_RECT_F hrc = D2D1::RectF(monCx - hw * 0.5f, monTop + 20.0f * d, monCx + hw * 0.5f, monTop + 20.0f * d + hh);
        selRt_->FillRoundedRectangle(D2D1::RoundedRect(hrc, 8.0f * d, 8.0f * d), col(0x181A20, 0.92f));
        selRt_->DrawRoundedRectangle(D2D1::RoundedRect(hrc, 8.0f * d, 8.0f * d), col(0x334155), 1.0f * d);
        if (fmtSelHint_) {
            selRt_->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), fmtSelHint_.Get(), hrc, col(0xF1F5F9));
        }
    }

    if (selRt_->EndDraw() == D2DERR_RECREATE_TARGET) {
        selBgBmp_.Reset();
        selRt_.Reset();
    }
}

LRESULT CALLBACK RecorderSession::selectWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    RecorderSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<RecorderSession*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<RecorderSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleSelectMsg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT RecorderSession::handleSelectMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        drawSelectionD2D();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return TRUE;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) { close(); return 0; }
        if (wp == VK_TAB && !selDragging_ && selHoverChain_.size() > 1) {
            cycleSelectHoverLevel((GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1);
            return 0;
        }
        return 0;
    case WM_MOUSEWHEEL: {
        if (selDragging_) return 0;
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (delta != 0 && selHoverChain_.size() > 1) cycleSelectHoverLevel(delta > 0 ? 1 : -1);
        return 0;
    }
    case WM_RBUTTONUP:
        close();
        return 0;
    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        selDragging_ = true;
        selMovedEnough_ = false;
        selStartPt_ = pt;
        selCurRect_ = RECT{ pt.x, pt.y, pt.x, pt.y };
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (selDragging_) {
            if (std::abs(pt.x - selStartPt_.x) >= 6 || std::abs(pt.y - selStartPt_.y) >= 6) {
                selMovedEnough_ = true;
            }
            selCurRect_ = RECT{
                std::min(selStartPt_.x, pt.x), std::min(selStartPt_.y, pt.y),
                std::max(selStartPt_.x, pt.x), std::max(selStartPt_.y, pt.y)
            };
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        updateSelectHover(pt);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd && selDragging_) {
            selDragging_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        if (!selDragging_) return 0;
        selDragging_ = false;
        ReleaseCapture();
        RECT chosenLocal{};
        HWND chosenHwnd = nullptr;
        if (selMovedEnough_ && rectW(selCurRect_) >= 64 && rectH(selCurRect_) >= 64) {
            chosenLocal = selCurRect_;
        } else if (selHasHover_ && rectW(selHoverRect_) >= 64 && rectH(selHoverRect_) >= 64) {
            chosenLocal = selHoverRect_;
            chosenHwnd = selHoverHwnd_;
        } else {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        RECT screenRc{
            chosenLocal.left + virtualBounds_.left,
            chosenLocal.top + virtualBounds_.top,
            chosenLocal.right + virtualBounds_.left,
            chosenLocal.bottom + virtualBounds_.top
        };
        finishAreaSelection(screenRc, chosenHwnd);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void RecorderSession::finishAreaSelection(RECT screenRect, HWND targetHwnd) {
    closeAreaSelection();
    recRc_ = screenRect;
    targetHwnd_ = (targetHwnd && IsWindow(targetHwnd) && IsWindowVisible(targetHwnd)) ? targetHwnd : nullptr;
    // 仅当用户曾开启窗口跟随、本次确实选中有效单窗口且系统支持 WGC 时自动沿用，否则默认区域录制
    windowFollowOn_ = (settings_.recWindowFollow && targetHwnd_ != nullptr && isWgcWindowCaptureSupported());

    POINT centerPt{ (recRc_.left + recRc_.right) / 2, (recRc_.top + recRc_.bottom) / 2 };
    dpi_ = getDpiScaleForPoint(centerPt);
    framePad_ = std::max(8, px(8.0f));

    // 1) 录制选区青蓝框窗口（Direct2D 抗锯齿逐像素 Alpha 分层窗口；录前允许截图，仅开始录制后启用 WDA_EXCLUDEFROMCAPTURE）
    frameHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED,
        kRecFrameClass, L"YGShot Record Frame",
        WS_POPUP | WS_VISIBLE,
        0, 0, 100, 100,
        nullptr, nullptr, hInst_, this);
    if (!frameHwnd_) { close(); return; }

    // 2) 深色 Direct2D 抗锯齿极简悬浮工具条（录前允许截图，仅开始录制后启用 WDA_EXCLUDEFROMCAPTURE）
    // 精确由最后一个按钮 TbClose 右边缘 + 8dp 右留白自动计算（454dp），严禁硬编码少算导致齿轮/关闭按钮被裁切
    barH_ = px(48.0f);
    barW_ = static_cast<int>(std::lround(barButtonRectF(TbClose).right + 8.0f * dpi_));
    barHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kRecBarClass, L"YGShot Record Bar",
        WS_POPUP | WS_VISIBLE,
        0, 0, barW_, barH_,
        nullptr, nullptr, hInst_, this);
    if (!barHwnd_) { close(); return; }

    int corner = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(barHwnd_, 33, &corner, sizeof(corner));

    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, roundStroke_.ReleaseAndGetAddressOf());
    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.0f * dpi_, L"zh-CN", fmtBarText_.ReleaseAndGetAddressOf());
    if (fmtBarText_) {
        fmtBarText_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmtBarText_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        configureSingleLineEllipsis(fmtBarText_.Get());
    }

    // 运镜打点热键体检：结果只在「设置 / 快捷键」那一项上展示（橙色标记 + 文字原因），
    // 工具条与录制流程不做任何额外提示。
    hkConflictKind_ = hotkeyConflictKind(settings_, settings_.hkZoomMark, &settings_.hkZoomMark);
    hkReservedClass_ = hotkeyReservedClass(settings_.hkZoomMark);

    updateFrameGeometry(false);
    positionBarBelowFrame();
    SetTimer(barHwnd_, kTimerRecUi, 100, nullptr);
    installPreRecEscHook();
    syncCameraPreview();
}

LRESULT CALLBACK RecorderSession::preRecEscHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN) && gActivePreRecSession) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if (kb && kb->vkCode == VK_ESCAPE) {
            auto* s = gActivePreRecSession;
            // 仅在录前微调态且未开设置弹窗、未开弹出菜单、未开始录制时响应 Esc 退出微调条
            if (s->open_ && !s->recorder_.isRecording() && s->barHwnd_ && !s->setHwnd_ && gModernMenuOpenCount.load() == 0) {
                PostMessageW(s->barHwnd_, WM_REC_PRE_ESC, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void RecorderSession::installPreRecEscHook() {
    removePreRecEscHook();
    gActivePreRecSession = this;
    preRecEscHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, preRecEscHookProc, GetModuleHandleW(nullptr), 0);
}

void RecorderSession::removePreRecEscHook() {
    if (preRecEscHook_) {
        UnhookWindowsHookEx(preRecEscHook_);
        preRecEscHook_ = nullptr;
    }
    if (gActivePreRecSession == this) {
        gActivePreRecSession = nullptr;
    }
}

// ==================== 选区蓝框微调与录制控制 ====================

void RecorderSession::updateFrameGeometry(bool recordingMode) {
    if (!frameHwnd_) return;
    LONG_PTR ex = GetWindowLongPtrW(frameHwnd_, GWL_EXSTYLE);
    if (recordingMode) ex |= WS_EX_TRANSPARENT;
    else ex &= ~WS_EX_TRANSPARENT;
    SetWindowLongPtrW(frameHwnd_, GWL_EXSTYLE, ex);

    // 仅录制中启用防入镜（WDA_EXCLUDEFROMCAPTURE），录前允许自由截图！
    const DWORD aff = recordingMode ? 0x00000011u : 0x00000000u;
    SetWindowDisplayAffinity(frameHwnd_, aff);
    // 工具条按开关决定是否入镜：默认不入镜（与录前自由截图无关，只在录制中生效）
    if (barHwnd_) SetWindowDisplayAffinity(barHwnd_, (recordingMode && !settings_.recBarInCapture) ? 0x00000011u : 0x00000000u);

    const int fw = rectW(recRc_) + framePad_ * 2;
    const int fh = rectH(recRc_) + framePad_ * 2;
    SetWindowPos(frameHwnd_, HWND_TOPMOST, recRc_.left - framePad_, recRc_.top - framePad_, fw, fh,
                 SWP_NOACTIVATE | SWP_FRAMECHANGED);
    drawFrameD2D();
}

void RecorderSession::positionBarBelowFrame() {
    if (!barHwnd_ || barMovedManually_) return;
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromRect(&recRc_, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& mon = mi.rcWork;

    int bx = (recRc_.left + recRc_.right - barW_) / 2;
    int by = recRc_.bottom + px(12.0f);
    if (by + barH_ > mon.bottom - 8) by = recRc_.top - barH_ - px(12.0f);
    if (by < mon.top + 8) by = mon.bottom - barH_ - 12;
    bx = std::clamp<int>(bx, mon.left + 8, mon.right - 8 - barW_);
    SetWindowPos(barHwnd_, HWND_TOPMOST, bx, by, barW_, barH_, SWP_NOACTIVATE);
}

void RecorderSession::persistSettings() {
    saveAppSettings(settings_);
    if (cb_.onSettingsChanged) cb_.onSettingsChanged(settings_);
}

void RecorderSession::syncCameraPreview() {
    if (settings_.recCamera) {
        if (!cameraWin_.isOpen()) {
            if (!cameraWin_.open(hInst_, settings_.recCamDeviceId, settings_.recCamStyle, recRc_, settings_.recCamMirror)) {
                settings_.recCamera = false;
                persistSettings();
                // 界面内深色胶囊提示，绝不再弹 Windows 系统通知
                showBarToast(tr(StrId::RecNoCamera));
            }
        } else {
            cameraWin_.setStyle(settings_.recCamStyle);
            cameraWin_.setMirror(settings_.recCamMirror);
            cameraWin_.setDevice(settings_.recCamDeviceId);
            if (recorder_.isRecording()) {
                cameraWin_.setExcludeFromCapture(true);
            }
        }
    } else {
        cameraWin_.close();
    }
}

void RecorderSession::startRecording() {
    if (starting_.load() || recorder_.isRecording()) return;
    tooltip_.hide();
    closeSettingsDialog();

    // 采集线程一开跑就出帧，防入镜不能等启动回调（实测会在开头 0.1 秒被完整录进去）：
    // 这里在启动线程之前就把红/黄选区框（始终）与工具条（按开关）排除出捕获，失败时由 onStartFinished 恢复。
    if (frameHwnd_) SetWindowDisplayAffinity(frameHwnd_, 0x00000011u);
    if (!settings_.recBarInCapture && barHwnd_) SetWindowDisplayAffinity(barHwnd_, 0x00000011u);

    // 若已开窗口跟随但在点击录制前窗口已失效，先明确提示并自动回退区域录制
    if (windowFollowOn_ && (!targetHwnd_ || !IsWindow(targetHwnd_) || IsIconic(targetHwnd_))) {
        windowFollowOn_ = false;
        showBarToast(tr(StrId::RecWinFollowInitFail));
    }

    RecordConfig cfg;
    cfg.captureRect = recRc_;
    cfg.targetWindow = windowFollowOn_ ? targetHwnd_ : nullptr;
    cfg.windowFollow = windowFollowOn_;
    cfg.resolutionMode = settings_.recResolution;
    cfg.fps = settings_.recFps;
    cfg.encoderMode = settings_.recEncoder;
    cfg.quality = settings_.recQuality;
    cfg.captureApi = settings_.recCaptureApi;
    cfg.gifResolution = settings_.gifResolution;
    cfg.gifFps = settings_.gifFps;
    cfg.exportAsGif = (settings_.recFormat == 1);
    cfg.enableSysAudio = settings_.recSysAudio;
    cfg.enableMicAudio = settings_.recMicAudio;
    cfg.zoomMarkHotkey = settings_.hkZoomMark;
    HWND barH = barHwnd_;
    cfg.onZoomMarked = [barH]() {
        if (barH) PostMessageW(barH, WM_REC_ZOOM_MARKED, 0, 0);
    };
    cfg.onWgcFallback = [barH](const std::wstring&) {
        if (barH) PostMessageW(barH, WM_REC_WGC_FALLBACK, 0, 0);
    };
    // 摄像头独立叠层：录中将预览浮窗设为防入镜（不烧死进桌面），同步提供帧流写入独立临时文件
    if (settings_.recCamera && cameraWin_.isOpen()) {
        cameraWin_.setExcludeFromCapture(true);
        cfg.camFrameProvider = [this](std::vector<uint8_t>& outBgra, int& outW, int& outH) -> bool {
            return cameraWin_.copyLatestFrameBgra(outBgra, outW, outH);
        };
    }

    // 关键：编码器初始化（DXGI 采集 + MF 硬编探测 + 缓冲分配）需要数百毫秒到一秒，
    // 若在 UI 线程同步等待，工具条就会整段卡死。这里改为后台线程启动，
    // 工具条立即切到「正在启动…」并保持 100% 顺滑响应（还能点 ✕ 放弃）。
    starting_.store(true);
    startResult_.store(0);
    recorder_.resetStartCancel();
    if (frameHwnd_) drawFrameD2D(); // 启动瞬间同步把选区框外扩到 recRc_ 外部，兜底不支持 WDA 的首帧采集
    recClickTick_ = GetTickCount64(); // 计时锚点＝点击瞬间：启动期间秒表照样在走
    lastBarSec_ = -1;
    lastBlinkPhase_ = -1;
    if (startThread_.joinable()) startThread_.join();
    if (barH) InvalidateRect(barH, nullptr, FALSE);

    startThread_ = std::thread([this, cfg, barH]() {
        // 启动线程自己也降一档：SetInputMediaType 会真正实例化硬编 MFT（实测 550ms 级），
        // 这一步是 CPU/GPU 密集的，绝不允许它抢占 UI 线程的时间片。
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        const bool ok = recorder_.start(cfg);
        startResult_.store(ok ? 1 : -1);
        if (barH) PostMessageW(barH, WM_REC_START_DONE, ok ? 1 : 0, 0);
    });
}

void RecorderSession::onStartFinished(bool ok) {
    if (!starting_.exchange(false)) return; // 原子防重入：WM_REC_START_DONE 与定时器兜底严格只执行一次
    if (!open_ || !barHwnd_) return;
    if (ok) {
        lastBarSec_ = -1;
        lastBlinkPhase_ = -1;
        removePreRecEscHook();
        // 低级鼠标/键盘钩子必须由「有消息泵的线程」安装：这里就是 UI 线程。
        // 以前装在后台启动线程上，回调投递不到（线程随后就退出），系统每次输入都要等到
        // LowLevelHooksTimeout 才放行 —— 那 0.5 秒的整机僵死就是这么来的。
        recorder_.attachInputHooks();
        updateFrameGeometry(true);
    } else {
        recorder_.detachInputHooks();
        cameraWin_.setExcludeFromCapture(false);
        if (frameHwnd_) {
            SetWindowDisplayAffinity(frameHwnd_, 0x00000000u); // 没录起来：恢复可截屏
            drawFrameD2D();
        }
        if (barHwnd_) SetWindowDisplayAffinity(barHwnd_, 0x00000000u); // 没录起来：恢复可截屏
        if (!recorder_.isStartCancelled()) {
            std::wstring err = recorder_.lastError();
            showBarToast(err.empty() ? tr(StrId::RecStartFail) : err);
        }
    }
    InvalidateRect(barHwnd_, nullptr, FALSE);
}

void RecorderSession::stopRecordingAndFinish() {
    if (!recorder_.isRecording()) return;
    auto finishCb = cb_.onFinished;
    auto notifyCb = cb_.onNotify;
    RecordedSessionResult res = recorder_.stop();
    cameraWin_.setExcludeFromCapture(false);
    close();
    if (res.ok && finishCb) {
        finishCb(std::move(res));
    } else if (!res.ok && notifyCb) {
        notifyCb(kAppName, res.error.empty() ? tr(StrId::RecNoValidVideo) : res.error.c_str());
    }
}

int RecorderSession::hitFrameHandle(POINT pt) const {
    if (recorder_.isRecording()) return -1;
    const int w = rectW(recRc_) + framePad_ * 2;
    const int h = rectH(recRc_) + framePad_ * 2;
    const int x0 = framePad_, y0 = framePad_, x1 = w - framePad_, y1 = h - framePad_;
    const int xm = (x0 + x1) / 2, ym = (y0 + y1) / 2;
    const POINT pts[8] = {
        { x0, y0 }, { xm, y0 }, { x1, y0 },
        { x1, ym }, { x1, y1 }, { xm, y1 },
        { x0, y1 }, { x0, ym }
    };
    const int r = framePad_ + 2;
    for (int i = 0; i < 8; ++i) {
        if (std::abs(pt.x - pts[i].x) <= r && std::abs(pt.y - pts[i].y) <= r) return i;
    }
    return 8;
}

void RecorderSession::releaseFrameRenderResources() {
    frameBrush_.Reset();
    frameDcRt_.Reset();
    if (frameMemDc_) {
        if (frameOldBmp_) {
            SelectObject(frameMemDc_, frameOldBmp_);
            frameOldBmp_ = nullptr;
        }
        DeleteDC(frameMemDc_);
        frameMemDc_ = nullptr;
    }
    if (frameDib_) {
        DeleteObject(frameDib_);
        frameDib_ = nullptr;
    }
    frameDibBits_ = nullptr;
    frameDibW_ = 0;
    frameDibH_ = 0;
}

void RecorderSession::drawFrameD2D() {
    if (!frameHwnd_ || !gfx().d2d) return;
    const int fw = rectW(recRc_) + framePad_ * 2;
    const int fh = rectH(recRc_) + framePad_ * 2;
    if (fw <= 0 || fh <= 0) return;

    // 复用成员级 memDC / 32bpp DIB / ID2D1DCRenderTarget / SolidColorBrush：
    // 平移选区或切状态时 0 分配复用同一画布，仅缩放改尺寸时才重建 DIBSection！
    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return;

    if (!frameMemDc_) {
        frameMemDc_ = CreateCompatibleDC(screenDc);
    }
    if (!frameMemDc_) {
        ReleaseDC(nullptr, screenDc);
        return;
    }

    if (!frameDib_ || !frameDibBits_ || frameDibW_ != fw || frameDibH_ != fh) {
        if (frameOldBmp_) {
            SelectObject(frameMemDc_, frameOldBmp_);
            frameOldBmp_ = nullptr;
        }
        if (frameDib_) {
            DeleteObject(frameDib_);
            frameDib_ = nullptr;
        }
        frameDibBits_ = nullptr;
        frameDibW_ = frameDibH_ = 0;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = fw;
        bmi.bmiHeader.biHeight = -fh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        frameDib_ = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &frameDibBits_, nullptr, 0);
        if (!frameDib_ || !frameDibBits_) {
            if (frameDib_) { DeleteObject(frameDib_); frameDib_ = nullptr; }
            ReleaseDC(nullptr, screenDc);
            return;
        }
        frameOldBmp_ = SelectObject(frameMemDc_, frameDib_);
        frameDibW_ = fw;
        frameDibH_ = fh;
    }

    if (!frameDcRt_) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        if (SUCCEEDED(gfx().d2d->CreateDCRenderTarget(&props, frameDcRt_.ReleaseAndGetAddressOf())) && frameDcRt_) {
            frameDcRt_->SetDpi(96.0f, 96.0f);
            frameDcRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            frameBrush_.Reset();
        }
    }
    if (frameDcRt_ && !frameBrush_) {
        frameDcRt_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0), frameBrush_.ReleaseAndGetAddressOf());
    }

    // 不再无条件 memset 整块 DIB（1080p 就是 8MB 内存写，开录瞬间正是在这个函数里被拖慢的）：
    // D2D 的 Clear(透明) 已经把整块目标清干净，只有 BindDC 失败时才需要手工清零兜底。
    bool needManualClear = true;

    if (frameDcRt_ && frameBrush_) {
        RECT bindRc{ 0, 0, fw, fh };
        if (SUCCEEDED(frameDcRt_->BindDC(frameMemDc_, &bindRc))) {
            needManualClear = false;
            const float d = dpi_;
            const float x0 = static_cast<float>(framePad_);
            const float y0 = static_cast<float>(framePad_);
            const float x1 = static_cast<float>(fw - framePad_);
            const float y1 = static_cast<float>(fh - framePad_);
            const bool isRec = recorder_.isRecording();
            const bool excludeBorder = isRec || starting_.load();
            const uint32_t lineRgb = isRec ? (recorder_.isPaused() ? 0xF59E0Bu : 0xEF4444u) : 0x38BDF8u;

            frameDcRt_->BeginDraw();
            frameDcRt_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

            // 录前微调态：在边框周围绘制极淡肉眼不可见的 10dp 宽命中带（alpha = 0.012），保证鼠标容易抓住四边，中间完全穿透
            if (!excludeBorder) {
                frameBrush_->SetColor(colorFromRGB(0x38BDF8, 0.012f));
                frameDcRt_->DrawRectangle(D2D1::RectF(x0, y0, x1, y1), frameBrush_.Get(), 10.0f * d);
            }

            // 选区外框柔和外轮廓 + 抗锯齿主框线：
            // 录制态与启动态整体外扩到 recRc_ 外部至少 +1px，确保即便在不支持 WDA_EXCLUDEFROMCAPTURE 的 GDI/虚拟机环境下，
            // 物理像素也绝不侵入录屏画面四边（仍稳稳落在 framePad_=8dp 窗口安全余量内）。
            const float strokeW = isRec ? std::max(2.0f, 2.0f * d) : std::max(2.0f, 2.2f * d);
            const float outerW = strokeW + 1.4f * d;
            const float outset = excludeBorder ? (outerW * 0.5f + 1.0f) : 0.5f;
            const D2D1_RECT_F borderRc = D2D1::RectF(x0 - outset, y0 - outset, x1 + outset, y1 + outset);
            frameBrush_->SetColor(colorFromRGB(0x000000, 0.35f));
            frameDcRt_->DrawRectangle(borderRc, frameBrush_.Get(), outerW);
            frameBrush_->SetColor(colorFromRGB(lineRgb, 1.0f));
            frameDcRt_->DrawRectangle(borderRc, frameBrush_.Get(), strokeW);

            // 录前 8 个 Direct2D 抗锯齿圆点手柄（外阴影 + 青蓝实心圆 + 白色平滑描边；启动/录制瞬间即隐藏，防侵入选区或错位）
            if (!excludeBorder) {
                const float xm = (x0 + x1) * 0.5f;
                const float ym = (y0 + y1) * 0.5f;
                const D2D1_POINT_2F pts[8] = {
                    { x0, y0 }, { xm, y0 }, { x1, y0 },
                    { x1, ym }, { x1, y1 }, { xm, y1 },
                    { x0, y1 }, { x0, ym }
                };
                const float r = std::max(4.5f, 5.2f * d);
                for (const auto& p : pts) {
                    frameBrush_->SetColor(colorFromRGB(0x000000, 0.32f));
                    frameDcRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(p.x, p.y + 0.8f * d), r + 1.4f * d, r + 1.4f * d), frameBrush_.Get());
                    frameBrush_->SetColor(colorFromRGB(0x38BDF8, 1.0f));
                    frameDcRt_->FillEllipse(D2D1::Ellipse(p, r, r), frameBrush_.Get());
                    frameBrush_->SetColor(colorFromRGB(0xFFFFFF, 1.0f));
                    frameDcRt_->DrawEllipse(D2D1::Ellipse(p, r, r), frameBrush_.Get(), std::max(1.4f, 1.6f * d));
                }
            }
            if (frameDcRt_->EndDraw() == D2DERR_RECREATE_TARGET) {
                frameBrush_.Reset();
                frameDcRt_.Reset();
            }
        }
    }

    if (needManualClear && frameDibBits_) {
        std::memset(frameDibBits_, 0, static_cast<size_t>(fw) * static_cast<size_t>(fh) * 4);
    }

    POINT winPos{ recRc_.left - framePad_, recRc_.top - framePad_ };
    SIZE winSz{ fw, fh };
    POINT srcPt{ 0, 0 };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(frameHwnd_, screenDc, &winPos, &winSz, frameMemDc_, &srcPt, 0, &bf, ULW_ALPHA);

    ReleaseDC(nullptr, screenDc);
}

LRESULT CALLBACK RecorderSession::frameWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    RecorderSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<RecorderSession*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<RecorderSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleFrameMsg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT RecorderSession::handleFrameMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR: {
        if (recorder_.isRecording()) break;
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        int h = hitFrameHandle(pt);
        LPCWSTR cur = IDC_SIZEALL;
        if (h == 0 || h == 4) cur = IDC_SIZENWSE;
        else if (h == 2 || h == 6) cur = IDC_SIZENESW;
        else if (h == 1 || h == 5) cur = IDC_SIZENS;
        else if (h == 3 || h == 7) cur = IDC_SIZEWE;
        SetCursor(LoadCursorW(nullptr, cur));
        return TRUE;
    }
    case WM_LBUTTONDBLCLK: {
        if (recorder_.isRecording()) return 0;
        MONITORINFO mi{ sizeof(mi) };
        GetMonitorInfoW(MonitorFromRect(&recRc_, MONITOR_DEFAULTTONEAREST), &mi);
        recRc_ = mi.rcMonitor;
        if (windowFollowOn_) {
            windowFollowOn_ = false;
            if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
        }
        updateFrameGeometry(false);
        positionBarBelowFrame();
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (recorder_.isRecording()) return 0;
        POINT cpt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        dragHandle_ = hitFrameHandle(cpt);
        GetCursorPos(&dragStartPt_);
        dragStartRc_ = recRc_;
        SetCapture(hwnd);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (dragHandle_ < 0 || recorder_.isRecording()) return 0;
        POINT cur{};
        GetCursorPos(&cur);
        int dx = cur.x - dragStartPt_.x;
        int dy = cur.y - dragStartPt_.y;
        RECT nr = dragStartRc_;
        if (dragHandle_ == 8) {
            OffsetRect(&nr, dx, dy);
        } else {
            if (dragHandle_ == 0 || dragHandle_ == 6 || dragHandle_ == 7) nr.left += dx;
            if (dragHandle_ == 2 || dragHandle_ == 3 || dragHandle_ == 4) nr.right += dx;
            if (dragHandle_ == 0 || dragHandle_ == 1 || dragHandle_ == 2) nr.top += dy;
            if (dragHandle_ == 4 || dragHandle_ == 5 || dragHandle_ == 6) nr.bottom += dy;
            if (nr.right - nr.left < 160) {
                if (dragHandle_ == 0 || dragHandle_ == 6 || dragHandle_ == 7) nr.left = nr.right - 160;
                else nr.right = nr.left + 160;
            }
            if (nr.bottom - nr.top < 120) {
                if (dragHandle_ == 0 || dragHandle_ == 1 || dragHandle_ == 2) nr.top = nr.bottom - 120;
                else nr.bottom = nr.top + 120;
            }
        }
        recRc_ = nr;
        if (windowFollowOn_) {
            windowFollowOn_ = false;
            if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
        }
        updateFrameGeometry(false);
        positionBarBelowFrame();
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd && dragHandle_ >= 0) {
            dragHandle_ = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP:
        if (dragHandle_ >= 0) { dragHandle_ = -1; ReleaseCapture(); }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ==================== 深色 Direct2D 抗锯齿极简悬浮工具条 ====================

D2D1_RECT_F RecorderSession::barButtonRectF(int idx) const {
    const float d = dpi_;
    const float y0 = 7.0f * d;
    const float y1 = static_cast<float>(barH_) - 7.0f * d;
    float x = 8.0f * d;
    auto nextRc = [&](float wDp, float gapDp) -> D2D1_RECT_F {
        D2D1_RECT_F r = D2D1::RectF(x, y0, x + wDp * d, y1);
        x = r.right + gapDp * d;
        return r;
    };
    D2D1_RECT_F r[TbCount]{};
    r[TbDrag]         = nextRc(18.0f, 4.0f);
    r[TbRecStop]      = nextRc(32.0f, 4.0f);
    r[TbPause]        = nextRc(28.0f, 6.0f);
    r[TbTimer]        = nextRc(74.0f, 12.0f);
    r[TbFormat]       = nextRc(64.0f, 4.0f);
    r[TbBarCapture]   = nextRc(32.0f, 4.0f);
    r[TbWindowFollow] = nextRc(32.0f, 4.0f);
    r[TbSysAudio]     = nextRc(32.0f, 4.0f);
    r[TbMicAudio]     = nextRc(32.0f, 4.0f);
    r[TbCamera]       = nextRc(32.0f, 12.0f);
    r[TbSettings]     = nextRc(32.0f, 4.0f);
    r[TbClose]        = nextRc(32.0f, 0.0f);
    return (idx >= 0 && idx < TbCount) ? r[idx] : D2D1::RectF();
}

int RecorderSession::hitBarButton(POINT pt) const {
    for (int i = 0; i < TbCount; ++i) {
        if (ptInF(pt, barButtonRectF(i))) return i;
    }
    return -1;
}

void RecorderSession::drawBarD2D() {
    if (!barHwnd_ || !gfx().init()) return;
    if (!barRt_) {
        D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties();
        D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(
            barHwnd_, D2D1::SizeU(static_cast<UINT32>(barW_), static_cast<UINT32>(barH_)));
        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rp, hp, barRt_.ReleaseAndGetAddressOf()))) return;
        barRt_->SetDpi(96.0f, 96.0f);
    }

    const float d = dpi_;
    const float W = static_cast<float>(barW_);
    const float H = static_cast<float>(barH_);
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(barRt_->CreateSolidColorBrush(colorFromRGB(0xF1F5F9), br.GetAddressOf())) || !br) {
        barRt_.Reset();
        return;
    }
    auto col = [&](uint32_t rgb, float a = 1.0f) -> ID2D1SolidColorBrush* {
        br->SetColor(colorFromRGB(rgb, a));
        return br.Get();
    };

    barRt_->BeginDraw();
    barRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // 全软件统一深炭黑风格（与截图、画布、剪辑界面 100% 一致）
    barRt_->Clear(colorFromRGB(0x181A20));
    barRt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), 10.0f * d, 10.0f * d),
                                 col(0x2F3545), 1.0f * d);

    for (int afterIdx : { TbTimer, TbCamera }) {
        D2D1_RECT_F rr = barButtonRectF(afterIdx);
        float sx = rr.right + 6.0f * d;
        barRt_->DrawLine(D2D1::Point2F(sx, 12.0f * d), D2D1::Point2F(sx, H - 12.0f * d), col(0x2E3342), 1.0f * d);
    }

    const bool isRec = recorder_.isRecording();
    const bool isPause = recorder_.isPaused();
    const bool isStarting = starting_.load(); // 后台启动编码器中：工具条保持顺滑并给出"正在启动"反馈

    for (int i = 0; i < TbCount; ++i) {
        D2D1_RECT_F r = barButtonRectF(i);
        float cx = (r.left + r.right) * 0.5f;
        float cy = (r.top + r.bottom) * 0.5f;
        bool hov = (i == hoverBtn_);

        if (i == TbDrag) {
            drawBarVectorIcon(barRt_.Get(), br.Get(), roundStroke_.Get(), cx, cy, 0, hov ? 0xCBD5E1 : 0x64748B, d);
        } else if (i == TbRecStop) {
            if (hov && !isStarting) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x2A2F3D));
            // 启动中：橙色半亮环，明确"正在准备，别重复点"
            const uint32_t ringRgb = isStarting ? 0x8A6A1F : 0xEF4444;
            barRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 10.5f * d, 10.5f * d), col(ringRgb), 1.8f * d);
            if (isRec) {
                float sq = 4.6f * d;
                barRt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - sq, cy - sq, cx + sq, cy + sq), 2.0f * d, 2.0f * d), col(0xEF4444));
            } else {
                barRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 6.2f * d, 6.2f * d), col(isStarting ? 0x8A6A1F : 0xEF4444));
            }
        } else if (i == TbPause) {
            if (isRec && hov) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x2A2F3D));
            uint32_t pCol = isRec ? 0xF1F5F9 : 0x475569;
            if (isRec && isPause) {
                ComPtr<ID2D1PathGeometry> tri;
                if (SUCCEEDED(gfx().d2d->CreatePathGeometry(tri.GetAddressOf())) && tri) {
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(tri->Open(sink.GetAddressOf())) && sink) {
                        sink->BeginFigure(D2D1::Point2F(cx - 4.0f * d, cy - 6.0f * d), D2D1_FIGURE_BEGIN_FILLED);
                        sink->AddLine(D2D1::Point2F(cx + 5.8f * d, cy));
                        sink->AddLine(D2D1::Point2F(cx - 4.0f * d, cy + 6.0f * d));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();
                        barRt_->FillGeometry(tri.Get(), col(pCol));
                    }
                }
            } else {
                barRt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.5f * d, cy - 6.0f * d, cx - 1.5f * d, cy + 6.0f * d), 1.5f * d, 1.5f * d), col(pCol));
                barRt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.5f * d, cy - 6.0f * d, cx + 4.5f * d, cy + 6.0f * d), 1.5f * d, 1.5f * d), col(pCol));
            }
        } else if (i == TbTimer) {
            barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x232630));
            // 录制中红点每 0.5 秒闪烁一次（暂停恒亮橙色，未开始恒灰，启动中橙色呼吸）
            const bool blinkOn = ((GetTickCount64() / 500) % 2) == 0;
            uint32_t dotCol = isRec ? (isPause ? 0xF59E0B : (blinkOn ? 0xEF4444 : 0x4A1D1D))
                                    : (isStarting ? (blinkOn ? 0xF59E0B : 0x5A3B12) : 0x64748B);
            barRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.left + 11.0f * d, cy), 3.6f * d, 3.6f * d), col(dotCol));
            // 计时从「点击开始」那一刻起算：编码器还在后台握手时也照样跳秒，
            // 用户点完立刻看到时间在走 + 红点在闪，不会觉得"点了没反应/卡住了"。
            // recorder_.elapsedMs() 的起算点同样是 start() 被调用的瞬间，接上后无缝。
            int64_t sec = 0;
            if (isRec) {
                sec = recorder_.elapsedMs() / 1000;
            } else if (isStarting && recClickTick_ != 0) {
                sec = static_cast<int64_t>((GetTickCount64() - recClickTick_) / 1000);
            }
            wchar_t tbuf[16]{};
            swprintf_s(tbuf, L"%02lld:%02lld", sec / 60, sec % 60);
            D2D1_RECT_F trc = D2D1::RectF(r.left + 17.0f * d, r.top, r.right - 4.0f * d, r.bottom);
            barRt_->DrawTextW(tbuf, static_cast<UINT32>(wcslen(tbuf)), fmtBarText_.Get(), trc,
                              col(isStarting ? 0xFCD34D : 0xE2E8F0));
        } else if (i == TbFormat) {
            barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col((!isRec && hov) ? 0x2E3342 : 0x232630));
            barRt_->DrawRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x334155), 1.0f * d);
            const wchar_t* fmtStr = (settings_.recFormat == 1) ? L"GIF" : L"MP4";
            D2D1_RECT_F trc = D2D1::RectF(r.left + 4.0f * d, r.top, r.right - 16.0f * d, r.bottom);
            barRt_->DrawTextW(fmtStr, static_cast<UINT32>(wcslen(fmtStr)), fmtBarText_.Get(), trc, col(isRec ? 0x64748B : 0xF1F5F9));
            float ax = r.right - 12.0f * d;
            uint32_t acol = isRec ? 0x64748B : 0x94A3B8;
            barRt_->DrawLine(D2D1::Point2F(ax - 3.2f * d, cy - 1.4f * d), D2D1::Point2F(ax, cy + 2.0f * d), col(acol), 1.5f * d, roundStroke_.Get());
            barRt_->DrawLine(D2D1::Point2F(ax, cy + 2.0f * d), D2D1::Point2F(ax + 3.2f * d, cy - 1.4f * d), col(acol), 1.5f * d, roundStroke_.Get());
        } else if (i == TbBarCapture) {
            const bool on = settings_.recBarInCapture;
            if (on) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x1E3A5F));
            else if (hov) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x2A2F3D));
            drawBarVectorIcon(barRt_.Get(), br.Get(), roundStroke_.Get(), cx, cy, on ? 7 : 8, on ? 0x38BDF8 : 0x94A3B8, d);
        } else if (i == TbWindowFollow) {
            bool on = windowFollowOn_;
            if (on) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x1E3A5F));
            else if (!isRec && hov) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x2A2F3D));
            uint32_t fg = on ? 0x38BDF8 : (isRec ? 0x475569 : 0x94A3B8);
            drawBarVectorIcon(barRt_.Get(), br.Get(), roundStroke_.Get(), cx, cy, 6, fg, d);
        } else if (i == TbSysAudio || i == TbMicAudio || i == TbCamera) {
            bool on = (i == TbSysAudio) ? settings_.recSysAudio : (i == TbMicAudio ? settings_.recMicAudio : settings_.recCamera);
            if (on) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x1E3A5F));
            else if (hov) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x2A2F3D));
            int kind = (i == TbSysAudio) ? 1 : (i == TbMicAudio ? 2 : 3);
            drawBarVectorIcon(barRt_.Get(), br.Get(), roundStroke_.Get(), cx, cy, kind, on ? 0x38BDF8 : 0x94A3B8, d);
        } else if (i == TbSettings) {
            if (setHwnd_) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x1E3A5F));
            else if (hov) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x2A2F3D));
            drawBarVectorIcon(barRt_.Get(), br.Get(), roundStroke_.Get(), cx, cy, 4, setHwnd_ ? 0x38BDF8 : 0xCBD5E1, d);
        } else if (i == TbClose) {
            if (hov) barRt_->FillRoundedRectangle(D2D1::RoundedRect(r, 8.0f * d, 8.0f * d), col(0x451A1A));
            drawBarVectorIcon(barRt_.Get(), br.Get(), roundStroke_.Get(), cx, cy, 5, 0xF87171, d);
        }
    }

    if (barRt_->EndDraw() == D2DERR_RECREATE_TARGET) barRt_.Reset();
}

LRESULT CALLBACK RecorderSession::barWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    RecorderSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<RecorderSession*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<RecorderSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleBarMsg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT RecorderSession::handleBarMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        drawBarD2D();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, (hoverBtn_ == TbDrag) ? IDC_SIZEALL : (hoverBtn_ >= 0 && hoverBtn_ != TbTimer ? IDC_HAND : IDC_ARROW)));
        return TRUE;
    case WM_TIMER:
        if (wp == kTimerRecUi && recorder_.isRecording()) {
            // 窗口跟随时实时同步青蓝边框紧贴移动后的目标窗口
            if (windowFollowOn_) {
                RECT liveRc = recorder_.currentCaptureRect();
                if (rectW(liveRc) > 32 && rectH(liveRc) > 32 &&
                    (liveRc.left != recRc_.left || liveRc.top != recRc_.top ||
                     liveRc.right != recRc_.right || liveRc.bottom != recRc_.bottom)) {
                    recRc_ = liveRc;
                    updateFrameGeometry(true);
                }
            }
            // 仅在计时秒数跳变时才重绘工具条（从每秒 10 次降为每秒 1 次，大幅减轻 DWM 负担）
            int64_t secNow = recorder_.elapsedMs() / 1000;
            bool needPaint = false;
            if (secNow != lastBarSec_) {
                lastBarSec_ = secNow;
                needPaint = true;
            }
            // 录制红点闪烁：0.5 秒相位翻转时重绘一次（每秒 2 次）
            const int64_t blinkPhase = static_cast<int64_t>(GetTickCount64() / 500);
            if (blinkPhase != lastBlinkPhase_) {
                lastBlinkPhase_ = blinkPhase;
                needPaint = true;
            }
            if (needPaint) InvalidateRect(hwnd, nullptr, FALSE);
        } else if (wp == kTimerRecUi && starting_.load()) {
            // 防丢消息兜底：若后台启动线程已完成但 WM_REC_START_DONE 延迟/丢失，定时器自动收口
            const int sr = startResult_.load();
            if (sr != 0) {
                onStartFinished(sr == 1);
                return 0;
            }
            // 启动中：红点 0.5 秒呼吸 + 秒表照走（计时锚点是点击那一刻），
            // 工具条照常响应，绝不阻塞、绝不假死。
            const int64_t phase = static_cast<int64_t>(GetTickCount64() / 500);
            const int64_t secNow = recClickTick_ ? static_cast<int64_t>((GetTickCount64() - recClickTick_) / 1000) : 0;
            if (phase != lastBlinkPhase_ || secNow != lastBarSec_) {
                lastBlinkPhase_ = phase;
                lastBarSec_ = secNow;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    case WM_REC_PRE_ESC:
        if (!recorder_.isRecording()) close();
        return 0;
    case WM_REC_START_DONE:
        onStartFinished(wp != 0);
        return 0;
    case WM_REC_ZOOM_MARKED:
        showBarToast(tr(StrId::RecZoomMarkedToast));
        return 0;
    case WM_REC_WGC_FALLBACK:
        windowFollowOn_ = false;
        showBarToast(tr(StrId::RecWinFollowInitFail));
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE: {
        if (barDragging_) {
            tooltip_.hide();
            POINT cur{};
            GetCursorPos(&cur);
            SetWindowPos(hwnd, HWND_TOPMOST, cur.x - barDragOff_.x, cur.y - barDragOff_.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitBarButton(pt);
        if (hit != hoverBtn_) {
            hoverBtn_ = hit;
            updateBarTooltip(hit);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        hoverBtn_ = downBtn_ = -1;
        tooltip_.hide();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN: {
        tooltip_.hide();
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitBarButton(pt);
        if (hit == TbDrag || hit < 0) {
            POINT cur{};
            GetCursorPos(&cur);
            RECT wr{};
            GetWindowRect(hwnd, &wr);
            barDragging_ = true;
            barMovedManually_ = true;
            barDragOff_ = POINT{ cur.x - wr.left, cur.y - wr.top };
            SetCapture(hwnd);
            return 0;
        }
        downBtn_ = hit;
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd && barDragging_) {
            barDragging_ = false;
        }
        return 0;
    case WM_LBUTTONUP: {
        if (barDragging_) { barDragging_ = false; ReleaseCapture(); return 0; }
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitBarButton(pt);
        int was = downBtn_;
        downBtn_ = -1;
        // 后台启动编码中：允许拖拽、关闭与再次点录制按钮取消启动，其余按钮忽略
        if (starting_.load() && hit >= 0 && hit != TbDrag && hit != TbClose && hit != TbRecStop) return 0;
        if (hit >= 0 && hit == was) {
            if (hit == TbRecStop) {
                toggleStartStop();
            } else if (hit == TbPause && recorder_.isRecording()) {
                recorder_.setPaused(!recorder_.isPaused());
                if (frameHwnd_) drawFrameD2D();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hit == TbFormat && !recorder_.isRecording()) {
                D2D1_RECT_F fr = barButtonRectF(TbFormat);
                POINT sp{ static_cast<LONG>(fr.left), static_cast<LONG>(fr.bottom + 4.0f * dpi_) };
                ClientToScreen(hwnd, &sp);
                int minW = static_cast<int>(std::lround(std::max(fr.right - fr.left, 96.0f * dpi_)));
                const bool excludePopup = (recorder_.isRecording() || starting_.load()) && !settings_.recBarInCapture;
                int sel = showModernPopupMenu(hwnd, sp, { L"MP4", L"GIF" }, settings_.recFormat, dpi_, true, minW, false, excludePopup);
                if (sel >= 0 && sel != settings_.recFormat) {
                    settings_.recFormat = sel;
                    persistSettings();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            } else if (hit == TbBarCapture) {
                // 工具条等自身 UI 是否进入录像：WDA 支持动态切换，录制中改也立即生效
                settings_.recBarInCapture = !settings_.recBarInCapture;
                persistSettings();
                if (recorder_.isRecording()) {
                    const DWORD aff = settings_.recBarInCapture ? 0x00000000u : 0x00000011u;
                    if (barHwnd_) SetWindowDisplayAffinity(barHwnd_, aff);
                    if (setHwnd_) SetWindowDisplayAffinity(setHwnd_, aff);
                }
                tooltip_.hide(); // 正在显示的提示还是旧开关状态，收起后下次悬停按新开关重设
                toast_.hide();   // 同步收起旧开关态的 Toast，避免残留入镜/不入镜不一致
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hit == TbWindowFollow && !recorder_.isRecording()) {
                if (windowFollowOn_) {
                    windowFollowOn_ = false;
                    settings_.recWindowFollow = false;
                    persistSettings();
                    showBarToast(tr(StrId::RecWinFollowOff));
                } else {
                    std::wstring reason;
                    if (!isWgcWindowCaptureSupported(&reason)) {
                        showBarToast(tr(StrId::RecWinFollowNoWgc));
                    } else {
                        // 若未绑定窗口，尝试按选区中心点探测下方可见顶层应用窗口
                        if (!targetHwnd_ || !IsWindow(targetHwnd_) || !IsWindowVisible(targetHwnd_)) {
                            RECT vb{ GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                                     GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN),
                                     GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN) };
                            auto wins = enumerateTopWindows(vb, { barHwnd_, frameHwnd_, setHwnd_ });
                            POINT cpt{ (recRc_.left + recRc_.right) / 2 - vb.left, (recRc_.top + recRc_.bottom) / 2 - vb.top };
                            for (const auto& w : wins) {
                                if (w.hwnd == barHwnd_ || w.hwnd == frameHwnd_ || w.hwnd == setHwnd_) continue;
                                if (PtInRect(&w.rect, cpt) && rectW(w.rect) >= 64 && rectH(w.rect) >= 64) {
                                    targetHwnd_ = w.hwnd;
                                    break;
                                }
                            }
                        }
                        if (!targetHwnd_ || !IsWindow(targetHwnd_) || !IsWindowVisible(targetHwnd_)) {
                            showBarToast(tr(StrId::RecWinFollowNoWin));
                        } else {
                            RECT wrc{};
                            if (FAILED(DwmGetWindowAttribute(targetHwnd_, DWMWA_EXTENDED_FRAME_BOUNDS, &wrc, sizeof(wrc))) ||
                                rectW(wrc) < 64 || rectH(wrc) < 64) {
                                GetWindowRect(targetHwnd_, &wrc);
                            }
                            if (rectW(wrc) >= 64 && rectH(wrc) >= 64) {
                                recRc_ = wrc;
                                updateFrameGeometry(false);
                                positionBarBelowFrame();
                            }
                            windowFollowOn_ = true;
                            settings_.recWindowFollow = true;
                            persistSettings();
                            showBarToast(tr(StrId::RecWinFollowOn));
                        }
                    }
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hit == TbSysAudio) {
                settings_.recSysAudio = !settings_.recSysAudio;
                if (recorder_.isRecording()) recorder_.setSysAudioEnabled(settings_.recSysAudio);
                persistSettings();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hit == TbMicAudio) {
                settings_.recMicAudio = !settings_.recMicAudio;
                if (recorder_.isRecording()) recorder_.setMicAudioEnabled(settings_.recMicAudio);
                persistSettings();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hit == TbCamera) {
                settings_.recCamera = !settings_.recCamera;
                syncCameraPreview();
                persistSettings();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hit == TbSettings) {
                if (setHwnd_) closeSettingsDialog();
                else openSettingsDialog();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hit == TbClose) {
                // 录制进行中点 ✕ 一律安全结束并进入剪辑器，绝不静默丢弃用户录像！
                if (recorder_.isRecording()) stopRecordingAndFinish();
                else close();
            }
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ==================== 深色屏幕录制设置弹窗（全软件统一暗黑色调，560x624） ====================

void RecorderSession::openSettingsDialog() {
    if (setHwnd_) { SetForegroundWindow(setHwnd_); return; }
    if (!gfx().init()) return;

    camDevices_ = enumerateCameraDevices();

    const int sw = px(560.0f);
    const int sh = px(624.0f);
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromRect(&recRc_, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& mon = mi.rcWork;
    int sx = mon.left + (rectW(mon) - sw) / 2;
    int sy = std::max<int>(mon.top + 8, mon.top + (rectH(mon) - sh) / 2);

    const bool excludeSet = (recorder_.isRecording() || starting_.load()) && !settings_.recBarInCapture;
    setHwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kRecSetClass, tr(StrId::RecSettingsTitle),
        WS_POPUP,
        sx, sy, sw, sh,
        barHwnd_, nullptr, hInst_, this);
    if (!setHwnd_) return;
    int corner = 2;
    DwmSetWindowAttribute(setHwnd_, 33, &corner, sizeof(corner));
    // 录制中打开设置：跟随工具条开关，默认不进入录像（显示前先设，防首帧闪入镜）
    if (excludeSet) SetWindowDisplayAffinity(setHwnd_, 0x00000011u);

    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 17.0f * dpi_, L"zh-CN", fmtTitle_.ReleaseAndGetAddressOf());
    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.5f * dpi_, L"zh-CN", fmtLabel_.ReleaseAndGetAddressOf());
    gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 13.5f * dpi_, L"zh-CN", fmtVal_.ReleaseAndGetAddressOf());
    if (fmtTitle_) { fmtTitle_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); configureSingleLineEllipsis(fmtTitle_.Get()); }
    if (fmtLabel_) { fmtLabel_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); configureSingleLineEllipsis(fmtLabel_.Get()); }
    if (fmtVal_)   { fmtVal_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); configureSingleLineEllipsis(fmtVal_.Get()); }
    if (!roundStroke_) {
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, roundStroke_.ReleaseAndGetAddressOf());
    }

    ShowWindow(setHwnd_, SW_SHOW);
    InvalidateRect(setHwnd_, nullptr, FALSE);
    UpdateWindow(setHwnd_);
    if (excludeSet) {
        DwmFlush();
        SetWindowDisplayAffinity(setHwnd_, 0x00000011u);
        DWORD curAff = 0;
        if (!GetWindowDisplayAffinity(setHwnd_, &curAff) || curAff != 0x00000011u) {
            SetWindowDisplayAffinity(setHwnd_, 0x00000011u);
        }
    }
}

void RecorderSession::closeSettingsDialog() {
    setRt_.Reset();
    fmtTitle_.Reset();
    fmtLabel_.Reset();
    fmtVal_.Reset();
    draggingQuality_ = false;
    recordingZoomMarkHk_ = false;
    if (setHwnd_) {
        HWND h = setHwnd_;
        setHwnd_ = nullptr;
        DestroyWindow(h);
    }
    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
}

void RecorderSession::pickSaveFolder() {
    ComPtr<IFileOpenDialog> dlg;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.GetAddressOf()))) && dlg) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        if (SUCCEEDED(dlg->Show(setHwnd_))) {
            ComPtr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(item.GetAddressOf())) && item) {
                PWSTR p = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                    settings_.recSaveDir = p;
                    CoTaskMemFree(p);
                    persistSettings();
                    if (setHwnd_) InvalidateRect(setHwnd_, nullptr, FALSE);
                }
            }
        }
    }
}

void RecorderSession::drawSettingsDialog() {
    if (!setHwnd_ || !gfx().init()) return;
    RECT rc{};
    GetClientRect(setHwnd_, &rc);
    if (!setRt_) {
        D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties();
        D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(
            setHwnd_, D2D1::SizeU(static_cast<UINT32>(rectW(rc)), static_cast<UINT32>(rectH(rc))));
        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rp, hp, setRt_.ReleaseAndGetAddressOf()))) return;
        setRt_->SetDpi(96.0f, 96.0f);
    }

    const float d = dpi_;
    const float W = static_cast<float>(rectW(rc));
    const float H = static_cast<float>(rectH(rc));

    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(setRt_->CreateSolidColorBrush(colorFromRGB(0xF1F5F9), br.GetAddressOf())) || !br) {
        setRt_.Reset();
        return;
    }
    auto col = [&](uint32_t rgb, float a = 1.0f) -> ID2D1SolidColorBrush* {
        br->SetColor(colorFromRGB(rgb, a));
        return br.Get();
    };

    setRt_->BeginDraw();
    setRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // 全软件统一深炭黑风格（AGENTS.md 第 9.9 条）
    setRt_->Clear(colorFromRGB(0x181A20));
    setRt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, W - 0.5f, H - 0.5f), 12.0f * d, 12.0f * d), col(0x2F3545), 1.0f * d);

    D2D1_RECT_F titleRc = D2D1::RectF(24.0f * d, 16.0f * d, W - 60.0f * d, 46.0f * d);
    setRt_->DrawTextW(tr(StrId::RecSettingsTitle), static_cast<UINT32>(wcslen(tr(StrId::RecSettingsTitle))),
                      fmtTitle_.Get(), titleRc, col(0xF8FAFC));
    rcSetClose_ = D2D1::RectF(W - 44.0f * d, 17.0f * d, W - 16.0f * d, 45.0f * d);
    if (hoverSetCtrl_ == 0) {
        setRt_->FillRoundedRectangle(D2D1::RoundedRect(rcSetClose_, 6.0f * d, 6.0f * d), col(0x2A2F3D));
    }
    drawBarVectorIcon(setRt_.Get(), br.Get(), roundStroke_.Get(),
                      (rcSetClose_.left + rcSetClose_.right) * 0.5f, (rcSetClose_.top + rcSetClose_.bottom) * 0.5f, 5, 0x94A3B8, d);

    const float padX = 24.0f * d;
    const float colGap = 20.0f * d;
    const float colW = (W - padX * 2.0f - colGap) * 0.5f;
    const float leftX = padX;
    const float rightX = padX + colW + colGap;
    const float boxH = 34.0f * d;

    auto drawDropdown = [&](float x, float y, const wchar_t* label, const std::wstring& val, D2D1_RECT_F& outRc, int ctrlId) {
        D2D1_RECT_F lrc = D2D1::RectF(x, y, x + colW, y + 20.0f * d);
        setRt_->DrawTextW(label, static_cast<UINT32>(wcslen(label)), fmtLabel_.Get(), lrc, col(0x94A3B8));
        outRc = D2D1::RectF(x, y + 24.0f * d, x + colW, y + 24.0f * d + boxH);
        setRt_->FillRoundedRectangle(D2D1::RoundedRect(outRc, 7.0f * d, 7.0f * d), col(hoverSetCtrl_ == ctrlId ? 0x2A2F3D : 0x232630));
        setRt_->DrawRoundedRectangle(D2D1::RoundedRect(outRc, 7.0f * d, 7.0f * d), col(hoverSetCtrl_ == ctrlId ? 0x475569 : 0x334155), 1.0f * d);
        D2D1_RECT_F vrc = D2D1::RectF(outRc.left + 12.0f * d, outRc.top, outRc.right - 26.0f * d, outRc.bottom);
        setRt_->DrawTextW(val.c_str(), static_cast<UINT32>(val.size()), fmtVal_.Get(), vrc, col(0xF1F5F9));
        float ax = outRc.right - 15.0f * d;
        float ay = (outRc.top + outRc.bottom) * 0.5f;
        setRt_->DrawLine(D2D1::Point2F(ax - 3.6f * d, ay - 1.6f * d), D2D1::Point2F(ax, ay + 2.0f * d), col(0x94A3B8), 1.5f * d, roundStroke_.Get());
        setRt_->DrawLine(D2D1::Point2F(ax, ay + 2.0f * d), D2D1::Point2F(ax + 3.6f * d, ay - 1.6f * d), col(0x94A3B8), 1.5f * d, roundStroke_.Get());
    };

    const wchar_t* resNames[3] = { tr(StrId::RecOrigSize), L"1080p", L"720p" };
    const wchar_t* gifResNames[3] = { tr(StrId::RecOrigSize), L"720p", L"480p" };
    const wchar_t* encNames[2] = { tr(StrId::RecEncHw), tr(StrId::RecEncSw) };
    const wchar_t* apiNames[3] = { tr(StrId::RecApiDxgi), tr(StrId::RecApiWgc), tr(StrId::RecApiGdi) };

    float y = 58.0f * d;
    drawDropdown(leftX, y, tr(StrId::RecResolution), resNames[std::clamp(settings_.recResolution, 0, 2)], rcSetRes_, 1);
    drawDropdown(rightX, y, tr(StrId::RecFps), std::to_wstring(settings_.recFps), rcSetFps_, 2);

    y = 128.0f * d;
    drawDropdown(leftX, y, tr(StrId::RecEncoder), encNames[std::clamp(settings_.recEncoder, 0, 1)], rcSetEnc_, 3);
    {
        D2D1_RECT_F lrc = D2D1::RectF(rightX, y, rightX + colW, y + 20.0f * d);
        setRt_->DrawTextW(tr(StrId::RecQuality), static_cast<UINT32>(wcslen(tr(StrId::RecQuality))), fmtLabel_.Get(), lrc, col(0x94A3B8));
        float cy = y + 24.0f * d + boxH * 0.5f;
        float trackL = rightX + 6.0f * d;
        float trackR = rightX + colW - 44.0f * d;
        rcSetQualTrack_ = D2D1::RectF(trackL, cy - 12.0f * d, trackR, cy + 12.0f * d);
        float frac = static_cast<float>(settings_.recQuality - 10) / 90.0f;
        float knobX = trackL + frac * (trackR - trackL);
        setRt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackL, cy - 2.5f * d, trackR, cy + 2.5f * d), 2.5f * d, 2.5f * d), col(0x334155));
        setRt_->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(trackL, cy - 2.5f * d, knobX, cy + 2.5f * d), 2.5f * d, 2.5f * d), col(0x38BDF8));
        setRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy), 7.0f * d, 7.0f * d), col(0xF8FAFC));
        setRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, cy), 7.0f * d, 7.0f * d), col(0x38BDF8), 2.0f * d);
        std::wstring pct = std::to_wstring(settings_.recQuality) + L"%";
        D2D1_RECT_F prc = D2D1::RectF(trackR + 8.0f * d, cy - 12.0f * d, rightX + colW, cy + 12.0f * d);
        setRt_->DrawTextW(pct.c_str(), static_cast<UINT32>(pct.size()), fmtVal_.Get(), prc, col(0xE2E8F0));
    }

    y = 198.0f * d;
    drawDropdown(leftX, y, tr(StrId::RecCaptureApi), apiNames[std::clamp(settings_.recCaptureApi, 0, 2)], rcSetApi_, 4);
    // 右列正好放置「运镜标记快捷键」录入框（点击后按组合键即可自定义，不增高弹窗）
    {
        D2D1_RECT_F lrc = D2D1::RectF(rightX, y, rightX + colW, y + 20.0f * d);
        setRt_->DrawTextW(tr(StrId::RecZoomMarkHk), static_cast<UINT32>(wcslen(tr(StrId::RecZoomMarkHk))), fmtLabel_.Get(), lrc, col(0x94A3B8));
        // 热键可用性提示（不新增一行，避免撑高弹窗）：右对齐一个小标签 + 输入框边框变琥珀
        const bool zmSingleKeyRisk = !settings_.hkZoomMark.empty() && settings_.hkZoomMark.keyCount() == 1 &&
                                     settings_.hkZoomMark.mods == 0 && !settings_.hkZoomMark.hasMouse();
        const wchar_t* hkWarn = (hkReservedClass_ == 2) ? tr(StrId::HkReserved)
                              : (hkReservedClass_ == 1) ? tr(StrId::HkCommonWarn)
                              : (hkConflictKind_ == 1)  ? tr(StrId::RecHkBadSelf)
                              : (hkConflictKind_ == 2)  ? tr(StrId::RecHkBadOther)
                              : zmSingleKeyRisk          ? tr(StrId::RecHkBadSingle)
                                                         : nullptr;
        const uint32_t warnCol = (hkReservedClass_ == 2) ? 0xEF4444u : 0xF59E0Bu;
        if (hkWarn && hkWarn[0] && !recordingZoomMarkHk_) {
            fmtLabel_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            setRt_->DrawTextW(hkWarn, static_cast<UINT32>(wcslen(hkWarn)), fmtLabel_.Get(), lrc, col(warnCol));
            fmtLabel_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        rcSetZoomMarkHk_ = D2D1::RectF(rightX, y + 24.0f * d, rightX + colW, y + 24.0f * d + boxH);
        const bool recHk = recordingZoomMarkHk_;
        setRt_->FillRoundedRectangle(D2D1::RoundedRect(rcSetZoomMarkHk_, 7.0f * d, 7.0f * d),
                                     col(recHk ? 0x2B2852 : (hoverSetCtrl_ == 14 ? 0x2A2F3D : 0x232630)));
        const uint32_t hkBorderCol = (hkReservedClass_ == 2) ? 0xEF4444u
                                   : (hkWarn ? 0xB45309u : 0x334155u);
        setRt_->DrawRoundedRectangle(D2D1::RoundedRect(rcSetZoomMarkHk_, 7.0f * d, 7.0f * d),
                                     col(recHk ? 0x8B7CFF : (hoverSetCtrl_ == 14 ? 0x475569 : hkBorderCol)),
                                     (recHk || hkWarn) ? 1.5f * d : 1.0f * d);
        std::wstring hkTxt = recHk ? std::wstring(tr(StrId::RecZoomMarkPress))
                                   : (settings_.hkZoomMark.empty() ? std::wstring(L"Alt + Z") : formatHotkey(settings_.hkZoomMark));
        D2D1_RECT_F vrc = D2D1::RectF(rcSetZoomMarkHk_.left + 12.0f * d, rcSetZoomMarkHk_.top, rcSetZoomMarkHk_.right - 12.0f * d, rcSetZoomMarkHk_.bottom);
        setRt_->DrawTextW(hkTxt.c_str(), static_cast<UINT32>(hkTxt.size()), fmtVal_.Get(), vrc, col(recHk ? 0xC4B5FD : 0xF1F5F9));
    }

    setRt_->DrawLine(D2D1::Point2F(padX, 272.0f * d), D2D1::Point2F(W - padX, 272.0f * d), col(0x2A2E3B), 1.0f * d);

    y = 286.0f * d;
    drawDropdown(leftX, y, tr(StrId::RecGifResolution), gifResNames[std::clamp(settings_.gifResolution, 0, 2)], rcSetGifRes_, 5);
    drawDropdown(rightX, y, tr(StrId::RecGifFps), std::to_wstring(settings_.gifFps), rcSetGifFps_, 6);

    y = 356.0f * d;
    std::wstring camLabel = camDevices_.empty() ? tr(StrId::RecNoCamera) : camDevices_[0].name;
    for (const auto& c : camDevices_) {
        if (!settings_.recCamDeviceId.empty() && c.id == settings_.recCamDeviceId) { camLabel = c.name; break; }
    }
    drawDropdown(rightX, y, tr(StrId::RecCamDevice), camLabel, rcSetCam_, 8);

    y = 426.0f * d;
    setRt_->DrawTextW(tr(StrId::RecCamStyle), static_cast<UINT32>(wcslen(tr(StrId::RecCamStyle))),
                      fmtLabel_.Get(), D2D1::RectF(leftX, y, leftX + 200.0f * d, y + 20.0f * d), col(0x94A3B8));
    const wchar_t* styleLbls[3] = { tr(StrId::RecCamRect), tr(StrId::RecCamCircle), tr(StrId::RecCamSquare) };
    const float cardW = 86.0f * d;
    const float cardH = 64.0f * d;
    for (int i = 0; i < 3; ++i) {
        float cx0 = leftX + static_cast<float>(i) * (cardW + 12.0f * d);
        rcSetCamStyle_[i] = D2D1::RectF(cx0, y + 26.0f * d, cx0 + cardW, y + 26.0f * d + cardH);
        bool sel = (settings_.recCamStyle == i);
        setRt_->FillRoundedRectangle(D2D1::RoundedRect(rcSetCamStyle_[i], 9.0f * d, 9.0f * d),
                                     col(sel ? 0x2563EB : (hoverSetCtrl_ == 9 + i ? 0x2A2F3D : 0x232630)));
        setRt_->DrawRoundedRectangle(D2D1::RoundedRect(rcSetCamStyle_[i], 9.0f * d, 9.0f * d),
                                     col(sel ? 0x38BDF8 : 0x334155), 1.0f * d);
        uint32_t fg = sel ? 0xFFFFFF : 0xCBD5E1;
        float ix = cx0 + cardW * 0.5f;
        float iy = y + 48.0f * d;
        if (i == 0) {
            setRt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ix - 13.0f * d, iy - 8.5f * d, ix + 13.0f * d, iy + 8.5f * d), 3.0f * d, 3.0f * d), col(fg), 1.8f * d);
        } else if (i == 1) {
            setRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(ix, iy), 9.5f * d, 9.5f * d), col(fg), 1.8f * d);
        } else {
            setRt_->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ix - 9.5f * d, iy - 9.5f * d, ix + 9.5f * d, iy + 9.5f * d), 3.0f * d, 3.0f * d), col(fg), 1.8f * d);
        }
        fmtVal_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        setRt_->DrawTextW(styleLbls[i], static_cast<UINT32>(wcslen(styleLbls[i])), fmtVal_.Get(),
                          D2D1::RectF(cx0, y + 62.0f * d, cx0 + cardW, y + 86.0f * d), col(fg));
        fmtVal_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    // 右侧空位放置「摄像头左右镜像」Toggle 开关（x=340..536, y=468..502，零重叠）
    {
        rcSetCamMirror_ = D2D1::RectF(leftX + 3.0f * (cardW + 12.0f * d) + 16.0f * d, y + 40.0f * d, W - padX, y + 76.0f * d);
        setRt_->FillRoundedRectangle(D2D1::RoundedRect(rcSetCamMirror_, 8.0f * d, 8.0f * d),
                                     col(hoverSetCtrl_ == 15 ? 0x2A2F3D : 0x232630));
        setRt_->DrawRoundedRectangle(D2D1::RoundedRect(rcSetCamMirror_, 8.0f * d, 8.0f * d),
                                     col(settings_.recCamMirror ? 0x38BDF8 : 0x334155), 1.0f * d);
        setRt_->DrawTextW(tr(StrId::RecCamMirror), static_cast<UINT32>(wcslen(tr(StrId::RecCamMirror))), fmtVal_.Get(),
                          D2D1::RectF(rcSetCamMirror_.left + 12.0f * d, rcSetCamMirror_.top, rcSetCamMirror_.right - 52.0f * d, rcSetCamMirror_.bottom),
                          col(0xE2E8F0));
        D2D1_RECT_F tg = D2D1::RectF(rcSetCamMirror_.right - 46.0f * d, rcSetCamMirror_.top + 8.0f * d,
                                     rcSetCamMirror_.right - 10.0f * d, rcSetCamMirror_.bottom - 8.0f * d);
        float th = tg.bottom - tg.top;
        setRt_->FillRoundedRectangle(D2D1::RoundedRect(tg, th * 0.5f, th * 0.5f), col(settings_.recCamMirror ? 0x38BDF8 : 0x475569));
        float kx = settings_.recCamMirror ? (tg.right - th * 0.5f) : (tg.left + th * 0.5f);
        setRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, (tg.top + tg.bottom) * 0.5f), th * 0.5f - 2.2f * d, th * 0.5f - 2.2f * d), col(0xFFFFFF));
    }

    setRt_->DrawLine(D2D1::Point2F(padX, 540.0f * d), D2D1::Point2F(W - padX, 540.0f * d), col(0x2A2E3B), 1.0f * d);
    const float botTop = 556.0f * d;
    const float botBot = 590.0f * d;
    std::wstring dirLine = std::wstring(tr(StrId::RecSaveDir)) + L"  " + settings_.recSaveDir;
    rcSetOpenDir_   = D2D1::RectF(W - padX - 58.0f * d, botTop, W - padX, botBot);
    rcSetChangeDir_ = D2D1::RectF(rcSetOpenDir_.left - 66.0f * d, botTop, rcSetOpenDir_.left - 8.0f * d, botBot);
    setRt_->DrawTextW(dirLine.c_str(), static_cast<UINT32>(dirLine.size()), fmtLabel_.Get(),
                      D2D1::RectF(padX, botTop, rcSetChangeDir_.left - 10.0f * d, botBot), col(0x94A3B8));

    fmtVal_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    setRt_->FillRoundedRectangle(D2D1::RoundedRect(rcSetChangeDir_, 6.0f * d, 6.0f * d), col(hoverSetCtrl_ == 12 ? 0x334155 : 0x232630));
    setRt_->DrawRoundedRectangle(D2D1::RoundedRect(rcSetChangeDir_, 6.0f * d, 6.0f * d), col(0x334155), 1.0f * d);
    setRt_->DrawTextW(tr(StrId::RecChangeDir), static_cast<UINT32>(wcslen(tr(StrId::RecChangeDir))), fmtVal_.Get(), rcSetChangeDir_, col(0xE2E8F0));
    setRt_->FillRoundedRectangle(D2D1::RoundedRect(rcSetOpenDir_, 6.0f * d, 6.0f * d), col(hoverSetCtrl_ == 13 ? 0x334155 : 0x232630));
    setRt_->DrawRoundedRectangle(D2D1::RoundedRect(rcSetOpenDir_, 6.0f * d, 6.0f * d), col(0x334155), 1.0f * d);
    setRt_->DrawTextW(tr(StrId::RecOpenDir), static_cast<UINT32>(wcslen(tr(StrId::RecOpenDir))), fmtVal_.Get(), rcSetOpenDir_, col(0xE2E8F0));
    fmtVal_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    if (setRt_->EndDraw() == D2DERR_RECREATE_TARGET) setRt_.Reset();
}

LRESULT CALLBACK RecorderSession::settingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    RecorderSession* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<RecorderSession*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<RecorderSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    if (self) return self->handleSettingsMsg(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT RecorderSession::handleSettingsMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto updateQualityFromX = [&](int mx) {
        float t = (static_cast<float>(mx) - rcSetQualTrack_.left) / std::max(1.0f, rcSetQualTrack_.right - rcSetQualTrack_.left);
        int q = 10 + static_cast<int>(std::lround(std::clamp(t, 0.0f, 1.0f) * 90.0f));
        q = (q / 5) * 5;
        q = std::clamp(q, 10, 100);
        if (q != settings_.recQuality) {
            settings_.recQuality = q;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    };

    switch (msg) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        drawSettingsDialog();
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, (hoverSetCtrl_ >= 0) ? IDC_HAND : IDC_ARROW));
        return TRUE;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (recordingZoomMarkHk_) {
            UINT vk = static_cast<UINT>(wp);
            if (vk == VK_ESCAPE) {
                recordingZoomMarkHk_ = false;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (modBitFromVk(vk) == 0 && isSupportedHotkeyVk(vk) && !isMouseHotkeyVk(vk)) {
                HotkeySpec hk{};
                hk.mods = HotkeyHookMatcher::currentAsyncMods();
                hk.vk = vk;
                if (normalizeHotkey(hk)) {
                    const int cls = hotkeyReservedClass(hk);
                    if (cls == 2) {
                        // 系统保留键：不写入、不生效、不保存，只留红字提示
                        hkReservedClass_ = 2;
                        hkConflictKind_ = 0;
                        recordingZoomMarkHk_ = false;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                    settings_.hkZoomMark = hk;
                    recordingZoomMarkHk_ = false;
                    // 录制中改也能立刻生效；同时重算冲突，别让用户改完还是"按了没反应"
                    recorder_.setZoomMarkHotkey(hk);
                    hkConflictKind_ = hotkeyConflictKind(settings_, settings_.hkZoomMark, &settings_.hkZoomMark);
                    hkReservedClass_ = cls;
                    persistSettings();
                    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        }
        if (wp == VK_ESCAPE) { closeSettingsDialog(); return 0; }
        break;
    case WM_MOUSEMOVE: {
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (draggingQuality_) { updateQualityFromX(pt.x); return 0; }
        int nh = -1;
        if (ptInF(pt, rcSetClose_)) nh = 0;
        else if (ptInF(pt, rcSetRes_)) nh = 1;
        else if (ptInF(pt, rcSetFps_)) nh = 2;
        else if (ptInF(pt, rcSetEnc_)) nh = 3;
        else if (ptInF(pt, rcSetApi_)) nh = 4;
        else if (ptInF(pt, rcSetGifRes_)) nh = 5;
        else if (ptInF(pt, rcSetGifFps_)) nh = 6;
        else if (ptInF(pt, rcSetCam_)) nh = 8;
        else if (ptInF(pt, rcSetCamStyle_[0])) nh = 9;
        else if (ptInF(pt, rcSetCamStyle_[1])) nh = 10;
        else if (ptInF(pt, rcSetCamStyle_[2])) nh = 11;
        else if (ptInF(pt, rcSetChangeDir_)) nh = 12;
        else if (ptInF(pt, rcSetOpenDir_)) nh = 13;
        else if (ptInF(pt, rcSetZoomMarkHk_)) nh = 14;
        else if (ptInF(pt, rcSetCamMirror_)) nh = 15;
        if (nh != hoverSetCtrl_) { hoverSetCtrl_ = nh; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (recordingZoomMarkHk_ && !ptInF(pt, rcSetZoomMarkHk_)) {
            recordingZoomMarkHk_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (ptInF(pt, rcSetClose_)) { closeSettingsDialog(); return 0; }
        if (ptInF(pt, rcSetZoomMarkHk_)) {
            recordingZoomMarkHk_ = !recordingZoomMarkHk_;
            SetFocus(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (ptInF(pt, rcSetCamMirror_)) {
            settings_.recCamMirror = !settings_.recCamMirror;
            persistSettings();
            syncCameraPreview();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (ptInF(pt, rcSetQualTrack_)) {
            draggingQuality_ = true;
            SetCapture(hwnd);
            updateQualityFromX(pt.x);
            return 0;
        }
        auto popupFor = [&](const D2D1_RECT_F& r, const std::vector<std::wstring>& opts, int cur) -> int {
            POINT sp{ static_cast<LONG>(r.left), static_cast<LONG>(r.bottom + 4.0f * dpi_) };
            ClientToScreen(hwnd, &sp);
            int wPx = static_cast<int>(std::lround(r.right - r.left));
            const bool excludePopup = (recorder_.isRecording() || starting_.load()) && !settings_.recBarInCapture;
            return showModernPopupMenu(hwnd, sp, opts, cur, dpi_, true, wPx, false, excludePopup);
        };
        if (ptInF(pt, rcSetRes_)) {
            int sel = popupFor(rcSetRes_, { tr(StrId::RecOrigSize), L"1080p", L"720p" }, settings_.recResolution);
            if (sel >= 0) { settings_.recResolution = sel; persistSettings(); InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        if (ptInF(pt, rcSetFps_)) {
            const int vals[3] = { 30, 60, 120 };
            int cur = (settings_.recFps == 60) ? 1 : (settings_.recFps == 120 ? 2 : 0);
            int sel = popupFor(rcSetFps_, { L"30", L"60", L"120" }, cur);
            if (sel >= 0) { settings_.recFps = vals[sel]; persistSettings(); InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        if (ptInF(pt, rcSetEnc_)) {
            int sel = popupFor(rcSetEnc_, { tr(StrId::RecEncHw), tr(StrId::RecEncSw) }, settings_.recEncoder);
            if (sel >= 0) { settings_.recEncoder = sel; persistSettings(); InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        if (ptInF(pt, rcSetApi_)) {
            int sel = popupFor(rcSetApi_, { tr(StrId::RecApiDxgi), tr(StrId::RecApiWgc), tr(StrId::RecApiGdi) }, settings_.recCaptureApi);
            if (sel >= 0) { settings_.recCaptureApi = sel; persistSettings(); InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        if (ptInF(pt, rcSetGifRes_)) {
            int sel = popupFor(rcSetGifRes_, { tr(StrId::RecOrigSize), L"720p", L"480p" }, settings_.gifResolution);
            if (sel >= 0) { settings_.gifResolution = sel; persistSettings(); InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        if (ptInF(pt, rcSetGifFps_)) {
            const int vals[3] = { 10, 15, 20 };
            int cur = (settings_.gifFps == 15) ? 1 : (settings_.gifFps == 20 ? 2 : 0);
            int sel = popupFor(rcSetGifFps_, { L"10", L"15", L"20" }, cur);
            if (sel >= 0) { settings_.gifFps = vals[sel]; persistSettings(); InvalidateRect(hwnd, nullptr, FALSE); }
            return 0;
        }
        if (ptInF(pt, rcSetCam_) && !camDevices_.empty()) {
            std::vector<std::wstring> opts;
            int cur = 0;
            for (size_t i = 0; i < camDevices_.size(); ++i) {
                opts.push_back(camDevices_[i].name);
                if (camDevices_[i].id == settings_.recCamDeviceId) cur = static_cast<int>(i);
            }
            int sel = popupFor(rcSetCam_, opts, cur);
            if (sel >= 0) {
                settings_.recCamDeviceId = camDevices_[static_cast<size_t>(sel)].id;
                persistSettings();
                syncCameraPreview();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        for (int i = 0; i < 3; ++i) {
            if (ptInF(pt, rcSetCamStyle_[i])) {
                settings_.recCamStyle = i;
                persistSettings();
                syncCameraPreview();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        if (ptInF(pt, rcSetChangeDir_)) { pickSaveFolder(); return 0; }
        if (ptInF(pt, rcSetOpenDir_)) {
            SHCreateDirectoryExW(nullptr, settings_.recSaveDir.c_str(), nullptr);
            ShellExecuteW(nullptr, L"open", settings_.recSaveDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (pt.y < px(50.0f)) {
            ReleaseCapture();
            SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        if (hoverSetCtrl_ != -1) {
            hoverSetCtrl_ = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd && draggingQuality_) {
            draggingQuality_ = false;
            persistSettings();
        }
        return 0;
    case WM_LBUTTONUP:
        if (draggingQuality_) {
            draggingQuality_ = false;
            ReleaseCapture();
            persistSettings();
        }
        return 0;
    case WM_CLOSE:
        closeSettingsDialog();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace yg
