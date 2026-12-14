#include "presenter.h"
#include "annotation.h"
#include "capture.h"
#include "dxgi_capture.h"
#include "lang.h"
#include "smart_erase.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <imm.h>

namespace yg {

namespace {

// 可旋转标注（文字 / 矩形 / 椭圆）的局部手柄矩形：文字取文本实际尺寸，形状取起终点外接框，再统一外扩 pad。
// 用模板避开 PresItem 是 PresenterSession 私有嵌套类型的限制（与截图侧 overlay.cpp 同款几何）。
template<typename ItemT>
inline D2D1_RECT_F rotatableLocalRect(const ItemT& a, float pad, bool isText, D2D1_SIZE_F textSize) {
    if (isText)
        return D2D1::RectF(a.start.x - pad, a.start.y - pad,
                           a.start.x + textSize.width + pad, a.start.y + textSize.height + pad);
    return expandRectF(makeNormRectF(a.start, a.end), pad);
}

constexpr wchar_t kPresCanvasClass[]     = L"YGShot_PresenterCanvas";
constexpr wchar_t kPresBarClass[]        = L"YGShot_PresenterBar";
constexpr wchar_t kPresSubBarClass[]     = L"YGShot_PresenterSubBar";
constexpr wchar_t kPresOutlineBarClass[] = L"YGShot_PresenterOutlineBar";
constexpr UINT_PTR kTimerAnim = 1;
constexpr int kHkPresExit       = 9102;
constexpr int kHkPresPass       = 9103;
constexpr UINT WM_APP_LASER_UPDATE = WM_APP + 17;
constexpr UINT WM_APP_HIDE_LASER_PROP = WM_APP + 18;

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
constexpr float kMaxMaskStrength = 20.0f; // 遮挡强度绘制端 w≈20 饱和，滑块/滚轮上限封到 20

// 选中已有图元时，把当前工具与「记住的子工具」同步到该图元类型（与截图侧一致）。
// Tool 是 PresenterSession 的私有嵌套枚举，文件级函数无法命名它，用模板推导。
template <typename T>
inline void adoptSelectedTool(T t, T& active,
                              T& lastShape, T& lastBrush, T& lastMask) {
    active = t;
    if (t == T::Rect || t == T::Ellipse || t == T::Triangle ||
        t == T::Line || t == T::Arrow || t == T::Distance ||
        t == T::Angle) lastShape = t;
    else if (t == T::Pen || t == T::Highlighter) lastBrush = t;
    else if (t == T::Mosaic || t == T::Blur || t == T::SmartErase) lastMask = t;
}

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
    case 3: { // Pen（45° 斜放铅笔轮廓图标）
        D2D1_MATRIX_3X2_F oldXf{};
        rt->GetTransform(&oldXf);
        rt->SetTransform(D2D1::Matrix3x2F::Rotation(-45.0f, D2D1::Point2F(cx, cy)) * oldXf);
        const float h = s * 0.36f;
        const float tipX = cx - s * 1.02f;
        const float shX  = cx - s * 0.48f;
        const float capX = cx + s * 0.66f;
        const float sepX = cx + s * 0.44f;
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(tipX, cy), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(shX, cy - h));
            sink->AddLine(D2D1::Point2F(capX, cy - h));
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(capX, cy + h), D2D1::SizeF(h, h), 0.0f,
                D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->AddLine(D2D1::Point2F(shX, cy + h));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->DrawGeometry(geo.Get(), br.Get(), sw * 0.92f, st.Get());
        }
        rt->DrawLine(D2D1::Point2F(sepX, cy - h), D2D1::Point2F(sepX, cy + h), br.Get(), sw * 0.88f, st.Get());
        rt->SetTransform(oldXf);
        break;
    }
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
    case 11: { // Triangle（等腰三角形轮廓）
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(cx, cy - s * 0.82f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(cx - s * 0.94f, cy + s * 0.78f));
            sink->AddLine(D2D1::Point2F(cx + s * 0.94f, cy + s * 0.78f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->DrawGeometry(geo.Get(), br.Get(), sw, st.Get());
        }
        break;
    }
    case 12: { // Distance（标尺测距图标）
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        D2D1_MATRIX_3X2_F oldXf{};
        rt->GetTransform(&oldXf);
        rt->SetTransform(D2D1::Matrix3x2F::Rotation(-45.0f, D2D1::Point2F(cx, cy)) * oldXf);
        rt->DrawLine(D2D1::Point2F(cx - s * 0.95f, cy), D2D1::Point2F(cx + s * 0.95f, cy), br.Get(), sw * 0.92f, st.Get());
        rt->DrawLine(D2D1::Point2F(cx - s * 0.95f, cy - s * 0.48f), D2D1::Point2F(cx - s * 0.95f, cy + s * 0.48f), br.Get(), sw * 0.92f, st.Get());
        rt->DrawLine(D2D1::Point2F(cx + s * 0.95f, cy - s * 0.48f), D2D1::Point2F(cx + s * 0.95f, cy + s * 0.48f), br.Get(), sw * 0.92f, st.Get());
        rt->DrawLine(D2D1::Point2F(cx, cy - s * 0.28f), D2D1::Point2F(cx, cy + s * 0.28f), br.Get(), sw * 0.80f, st.Get());
        rt->SetTransform(oldXf);
        break;
    }
    case 13: { // Angle（角度测量图标：两条射线 + 内侧圆弧）
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        D2D1_POINT_2F v{ cx - s * 0.85f, cy + s * 0.72f };
        D2D1_POINT_2F a1{ cx + s * 0.90f, cy + s * 0.72f };
        D2D1_POINT_2F a2{ cx + s * 0.55f, cy - s * 0.80f };
        rt->DrawLine(v, a1, br.Get(), sw, st.Get());
        rt->DrawLine(v, a2, br.Get(), sw, st.Get());
        float ar = s * 0.82f;
        float ang2 = std::atan2(a2.y - v.y, a2.x - v.x);
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(v.x + ar, v.y), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddArc(D2D1::ArcSegment(
                D2D1::Point2F(v.x + std::cos(ang2) * ar, v.y + std::sin(ang2) * ar),
                D2D1::SizeF(ar, ar), 0.0f,
                D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            rt->DrawGeometry(geo.Get(), br.Get(), sw * 0.82f, st.Get());
        }
        break;
    }
    case 14: { // Watermark（平铺水印图标：圆角方框 + 3 条斜向水印纹）
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        D2D1_RECT_F box = D2D1::RectF(cx - s * 0.96f, cy - s * 0.82f, cx + s * 0.96f, cy + s * 0.82f);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 2.0f * dpi, 2.0f * dpi), br.Get(), sw * 0.85f);
        rt->DrawLine(D2D1::Point2F(cx - s * 0.62f, cy - s * 0.08f), D2D1::Point2F(cx - s * 0.06f, cy - s * 0.56f), br.Get(), sw * 0.82f, st.Get());
        rt->DrawLine(D2D1::Point2F(cx - s * 0.52f, cy + s * 0.50f), D2D1::Point2F(cx + s * 0.52f, cy - s * 0.42f), br.Get(), sw * 0.82f, st.Get());
        rt->DrawLine(D2D1::Point2F(cx + s * 0.08f, cy + s * 0.56f), D2D1::Point2F(cx + s * 0.64f, cy + s * 0.08f), br.Get(), sw * 0.82f, st.Get());
        break;
    }
    case 15: { // SmartErase（智能橡皮擦图标：斜切机身 + 中缝 + 底部擦除基线）
        D2D1_POINT_2F p0{ cx - s * 0.10f, cy - s * 0.86f };
        D2D1_POINT_2F p1{ cx + s * 0.88f, cy - s * 0.08f };
        D2D1_POINT_2F p2{ cx + s * 0.06f, cy + s * 0.78f };
        D2D1_POINT_2F p3{ cx - s * 0.56f, cy + s * 0.78f };
        D2D1_POINT_2F p4{ cx - s * 0.88f, cy + s * 0.42f };
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(p1);
            sink->AddLine(p2);
            sink->AddLine(p3);
            sink->AddLine(p4);
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            rt->DrawGeometry(geo.Get(), br.Get(), sw * 0.95f);
        }
        rt->DrawLine(D2D1::Point2F(cx - s * 0.48f, cy - s * 0.22f),
                     D2D1::Point2F(cx + s * 0.46f, cy + s * 0.36f), br.Get(), sw * 0.85f);
        rt->DrawLine(D2D1::Point2F(cx - s * 0.86f, cy + s * 0.82f),
                     D2D1::Point2F(cx + s * 0.86f, cy + s * 0.82f), br.Get(), sw * 0.9f);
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

bool PresenterSession::start(HINSTANCE hInst, HotkeySpec passHotkey, std::function<void()> onClosed) {
    if (active_) {
        stop();
        return true;
    }
    if (!gfx().init()) return false;

    hInst_ = hInst;
    passHotkey_ = passHotkey;
    passHotkeySuspended_ = false;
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

    tool_ = Tool::None;
    prevTool_ = Tool::None;
    board_ = BoardMode::Transparent;
    clickThrough_ = false;
    showLaser_ = false;
    laserPropActive_ = false;
    showRipple_ = true;
    showKeyOsd_ = true;
    laserRenderPending_ = false;
    barDragCandidate_ = false;
    draggingBar_ = false;
    subBarsBelow_ = false;
    drawing_ = false;
    items_.clear();
    undoStack_.clear();
    redoStack_.clear();
    laserStrokes_.clear();
    ripples_.clear();
    keyOsdText_.clear();
    keyOsdUntil_ = 0;
    hoverMain_ = downMain_ = hoverSub_ = downSub_ = hoverOutline_ = downOutline_ = -1;
    hoverSlider_ = draggingSlider_ = hoverOutlineSlider_ = draggingOutlineSlider_ = sliderUndoPushed_ = false;
    hoverWmAngle_ = draggingWmAngle_ = hoverWmOpacity_ = draggingWmOpacity_ = false;
    thirdBarIsDist_ = thirdBarIsAngle_ = thirdBarIsWm_ = false;
    wmEditing_ = false;
    wmEditBuf_.clear();
    wmImeComp_.clear();
    wmEditCaret_ = wmEditAnchor_ = 0;
    selectedItem_ = hoverItem_ = -1;
    pendingSelect_ = false;
    pendingSelectIdx_ = -1;
    movingItem_ = resizingTextItem_ = rotatingTextItem_ = resizingItem_ = itemDragUndoPushed_ = false;
    dragArrowHandle_ = -1;
    cornerDragIdx_ = -1;
    textEditing_ = false;
    registerPassHotkey(true);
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

    barW_ = px(24.0f) + MbCount * px(34.0f);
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

    registerSessionHotkeys(true);

    layoutSubBar();
    renderCanvas();
    ShowWindow(canvasHwnd_, SW_SHOW);
    ShowWindow(barHwnd_, SW_SHOWNOACTIVATE);
    SetWindowPos(barHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) {
        SetWindowPos(subBarHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    SetTimer(barHwnd_, kTimerAnim, 16, nullptr);
    return true;
}

void PresenterSession::stop() {
    if (!active_ && !canvasHwnd_ && !barHwnd_ && !subBarHwnd_ && !outlineBarHwnd_ && !mouseHook_ && !keyHook_) return;
    textEditing_ = false;
    textSelecting_ = false;
    textDraggingBox_ = false;
    textResizingBox_ = false;
    distEditing_ = false;
    distEditInBar_ = false;
    distEditIdx_ = -1;
    distEditBuf_.clear();
    distEditCaret_ = 0;
    distEditAnchor_ = 0;
    distEditSelecting_ = false;
    angleWaitingSecondArm_ = false;
    angleDragHandle_ = -1;
    distDragHandle_ = -1;
    triAnchorIdx_ = -1;
    triSegIdx_ = -1;
    triSegPendingAdd_ = false;
    wmEditing_ = false;
    wmEditBuf_.clear();
    wmImeComp_.clear();
    wmEditCaret_ = wmEditAnchor_ = 0;
    hoverWmAngle_ = draggingWmAngle_ = hoverWmOpacity_ = draggingWmOpacity_ = false;
    thirdBarIsWm_ = false;
    textBuf_.clear();
    selectedItem_ = hoverItem_ = -1;
    pendingSelect_ = false;
    pendingSelectIdx_ = -1;
    movingItem_ = resizingTextItem_ = rotatingTextItem_ = resizingItem_ = false;
    dragArrowHandle_ = -1;
    cornerDragIdx_ = -1;
    active_ = false;
    if (gActivePresenter == this) gActivePresenter = nullptr;

    if (mouseHook_) { UnhookWindowsHookEx(mouseHook_); mouseHook_ = nullptr; }
    if (keyHook_)   { UnhookWindowsHookEx(keyHook_);   keyHook_ = nullptr; }

    if (barHwnd_) {
        KillTimer(barHwnd_, kTimerAnim);
        registerSessionHotkeys(false);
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
    releaseDesktopSnap();
    DxgiCapturer::instance().clearFrameCache();
    items_.clear(); items_.shrink_to_fit();
    undoStack_.clear(); undoStack_.shrink_to_fit();
    redoStack_.clear(); redoStack_.shrink_to_fit();
    laserStrokes_.clear();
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

// 工具条内存 DC 复用：尺寸不变时直接复用同一组 HDC/位图，避免每次悬停重绘都新建并销毁 GDI 对象
HDC PresenterSession::acquireBarSurface(BarSurface& surface, HDC refDc, int w, int h) {
    if (w <= 0 || h <= 0 || !refDc) return nullptr;
    if (surface.dc && surface.bmp && surface.w == w && surface.h == h) return surface.dc;
    if (surface.dc) {
        if (surface.oldBmp) SelectObject(surface.dc, surface.oldBmp);
        DeleteDC(surface.dc);
        surface.dc = nullptr;
    }
    if (surface.bmp) {
        DeleteObject(surface.bmp);
        surface.bmp = nullptr;
    }
    surface.oldBmp = nullptr;
    HDC mem = CreateCompatibleDC(refDc);
    if (!mem) return nullptr;
    HBITMAP bmp = CreateCompatibleBitmap(refDc, w, h);
    if (!bmp) {
        DeleteDC(mem);
        return nullptr;
    }
    surface.dc = mem;
    surface.bmp = bmp;
    surface.oldBmp = SelectObject(mem, bmp);
    surface.w = w;
    surface.h = h;
    return mem;
}

ComPtr<ID2D1SolidColorBrush> PresenterSession::barBrushFor(const D2D1_COLOR_F& color) {
    ID2D1RenderTarget* rt = uiRt_.Get();
    if (!rt) return ComPtr<ID2D1SolidColorBrush>();
    if (barBrushOwner_ != rt) { // 渲染目标变了，旧画刷全部作废
        barBrushCache_.clear();
        barBrushOwner_ = rt;
    }
    for (const auto& e : barBrushCache_) {
        if (e.color.r == color.r && e.color.g == color.g &&
            e.color.b == color.b && e.color.a == color.a) {
            return e.brush;
        }
    }
    ComPtr<ID2D1SolidColorBrush> brush;
    if (FAILED(rt->CreateSolidColorBrush(color, &brush))) return brush;
    if (barBrushCache_.size() >= 128) barBrushCache_.clear();
    barBrushCache_.push_back(BrushEntry{ color, brush });
    return brush;
}

ComPtr<IDWriteTextFormat> PresenterSession::textFormatFor(const wchar_t* family, DWRITE_FONT_WEIGHT weight,
                                                          DWRITE_FONT_STYLE style, float size, const wchar_t* locale,
                                                          DWRITE_TEXT_ALIGNMENT alignH,
                                                          DWRITE_PARAGRAPH_ALIGNMENT alignV) {
    if (!family) family = L"Microsoft YaHei UI";
    if (!locale) locale = L"zh-CN";
    for (const auto& e : textFormatCache_) {
        if (e.size == size && e.weight == weight && e.style == style &&
            e.alignH == alignH && e.alignV == alignV &&
            e.family == family && e.locale == locale) {
            return e.format;
        }
    }
    ComPtr<IDWriteTextFormat> fmt;
    if (!gfx().dwrite) return fmt;
    if (FAILED(gfx().dwrite->CreateTextFormat(family, nullptr, weight, style,
                                              DWRITE_FONT_STRETCH_NORMAL, size, locale, &fmt)) || !fmt) {
        return ComPtr<IDWriteTextFormat>();
    }
    fmt->SetTextAlignment(alignH);
    fmt->SetParagraphAlignment(alignV);
    if (textFormatCache_.size() >= 64) textFormatCache_.clear();
    TextFormatEntry e;
    e.family = family;
    e.locale = locale;
    e.size = size;
    e.weight = weight;
    e.style = style;
    e.alignH = alignH;
    e.alignV = alignV;
    e.format = fmt;
    textFormatCache_.push_back(std::move(e));
    return fmt;
}

void PresenterSession::discardUiRt() {
    uiRt_.Reset();
    barBrushCache_.clear();
    barBrushOwner_ = nullptr;
}

void PresenterSession::releaseSurface() {
    // 严格先释放依赖 RenderTarget 的画刷和位图，再释放 RenderTarget 与 GPU 设备
    desktopSnapBrush_.Reset();
    desktopSnapBmp_.Reset();
    roundStyle_.Reset();
    dashStyle_.Reset();
    barBrushCache_.clear();
    barBrushOwner_ = nullptr;
    for (BarSurface* s : { &barSurf_, &subBarSurf_, &outlineSurf_ }) {
        if (s->dc) {
            if (s->oldBmp) SelectObject(s->dc, s->oldBmp);
            DeleteDC(s->dc);
            s->dc = nullptr;
        }
        if (s->bmp) {
            DeleteObject(s->bmp);
            s->bmp = nullptr;
        }
        s->oldBmp = nullptr;
        s->w = 0;
        s->h = 0;
    }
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
        pendingSelect_ = false;
        pendingSelectIdx_ = -1;
        movingItem_ = false;
        rotatingTextItem_ = false;
        resizingItem_ = false;
        dragArrowHandle_ = -1;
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
            bool hasMag = (tool_ == Tool::Magnifier) || hasMagnifierItem();
            if (hasMag) ensureDesktopSnap(true);
        }
    }
    SetWindowLongPtrW(canvasHwnd_, GWL_EXSTYLE, ex);
    if (clickThrough_ && useGpuCanvas_) {
        SetLayeredWindowAttributes(canvasHwnd_, 0, 255, LWA_ALPHA);
    }
    SetWindowPos(canvasHwnd_, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    layoutSubBar();
    dirty_ = true;
    renderCanvas();
    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
}

void PresenterSession::registerPassHotkey(bool enable) {
    if (!barHwnd_) return;
    UnregisterHotKey(barHwnd_, kHkPresPass);
    passHookActive_ = false;
    passMatcher_.reset();
    if (enable && active_ && !passHotkeySuspended_ && !textEditing_ && !distEditing_ && !wmEditing_ && !passHotkey_.empty()) {
        if (passHotkey_.canUseRegisterHotKey()) {
            RegisterHotKey(barHwnd_, kHkPresPass, passHotkey_.mods, passHotkey_.vk);
        } else {
            passHookActive_ = true;
        }
    }
}

void PresenterSession::registerSessionHotkeys(bool enable) {
    if (!barHwnd_) return;
    if (enable && active_) {
        RegisterHotKey(barHwnd_, kHkPresExit, 0, VK_ESCAPE);
        registerPassHotkey(true);
    } else {
        UnregisterHotKey(barHwnd_, kHkPresExit);
        registerPassHotkey(false);
    }
}

void PresenterSession::setPassHotkey(HotkeySpec passHotkey) {
    passHotkey_ = passHotkey;
    if (active_) {
        registerPassHotkey(true);
        if (hoverMain_ == MbPass) {
            dirty_ = true;
            renderCanvas();
        }
    }
}

void PresenterSession::setPassHotkeySuspended(bool suspend) {
    passHotkeySuspended_ = suspend;
    if (active_) {
        registerPassHotkey(!suspend);
    }
}

void PresenterSession::pushUndo() {
    if (undoStack_.size() >= 60) undoStack_.erase(undoStack_.begin());
    undoStack_.push_back(items_);
    redoStack_.clear();
}

bool PresenterSession::pickCustomColor(uint32_t initialRgb, uint32_t& outRgb) {
    // 选色框期间临时注销会话热键，防止误退画布或误切穿透
    registerSessionHotkeys(false);
    inModalDialog_ = true;
    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = barHwnd_ ? barHwnd_ : canvasHwnd_;
    cc.lpCustColors = customColors_;
    cc.rgbResult = RGB((initialRgb >> 16) & 0xFF, (initialRgb >> 8) & 0xFF, initialRgb & 0xFF);
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;
    BOOL ok = ChooseColorW(&cc);
    inModalDialog_ = false;
    if (barHwnd_ && active_) {
        registerSessionHotkeys(true);
        SetWindowPos(barHwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    if (subBarHwnd_ && active_ && shouldShowSubBar()) {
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
    // 字体菜单/系统字体框期间临时注销会话热键，防止误退画布或误切穿透
    registerSessionHotkeys(false);
    HWND owner = canvasHwnd_ ? canvasHwnd_ : barHwnd_;
    bool ok = pickFontFamilyMenu(owner, screenPt, currentFamily, outFamily, excludeScreenRect);
    if (barHwnd_ && active_) {
        registerSessionHotkeys(true);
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

    // 智能橡皮擦：透明模式基于桌面快照执行双阶段内容识别填充；白板/黑板模式直接生成纯色羽化补丁
    if (item.tool == Tool::SmartErase) {
        item.maskImg.reset();
        item.maskScaleX = 1.0f;
        item.maskScaleY = 1.0f;
        if (board_ == BoardMode::Transparent) {
            if (desktopSnap_.width != fullW || desktopSnap_.height != fullH) {
                ensureDesktopSnap(false);
            }
            if (desktopSnap_.empty()) return;

            // 若已有其他智能橡皮擦补丁，仅在当前目标外扩 128px 局部 ROI 内叠合（> smart_erase 最大 92px 半径），
            // 消除整屏深拷贝峰值并保持算法上下文像素完全等价。
            bool hasOtherErase = false;
            for (const auto& existing : items_) {
                if (&existing != &item && existing.tool == Tool::SmartErase && hasImage(existing.maskImg)) {
                    hasOtherErase = true;
                    break;
                }
            }
            RECT outRect{};
            ImageBuffer patchBuf;
            bool ok = false;
            if (hasOtherErase) {
                constexpr int kSafePad = 128;
                float bx0 = 0.0f, by0 = 0.0f, bx1 = 0.0f, by1 = 0.0f;
                if (isBrush) {
                    const float halfD = maskBrushDiameter(item.width) * dpi_ * 0.5f + 4.0f;
                    bx0 = bx1 = item.pts[0].x;
                    by0 = by1 = item.pts[0].y;
                    for (const auto& pt : item.pts) {
                        bx0 = std::min(bx0, pt.x); by0 = std::min(by0, pt.y);
                        bx1 = std::max(bx1, pt.x); by1 = std::max(by1, pt.y);
                    }
                    bx0 -= halfD; by0 -= halfD; bx1 += halfD; by1 += halfD;
                } else {
                    bx0 = std::min(item.start.x, item.end.x);
                    by0 = std::min(item.start.y, item.end.y);
                    bx1 = std::max(item.start.x, item.end.x);
                    by1 = std::max(item.start.y, item.end.y);
                }
                const int rx0 = std::clamp(static_cast<int>(std::floor(bx0)) - kSafePad, 0, fullW - 1);
                const int ry0 = std::clamp(static_cast<int>(std::floor(by0)) - kSafePad, 0, fullH - 1);
                const int rx1 = std::clamp(static_cast<int>(std::ceil(bx1)) + kSafePad, rx0 + 1, fullW);
                const int ry1 = std::clamp(static_cast<int>(std::ceil(by1)) + kSafePad, ry0 + 1, fullH);
                ImageBuffer roiImg = cropImage(desktopSnap_, RECT{ rx0, ry0, rx1, ry1 });
                if (roiImg.empty()) return;

                for (const auto& existing : items_) {
                    if (&existing == &item || existing.tool != Tool::SmartErase || !hasImage(existing.maskImg)) continue;
                    const auto& em = *existing.maskImg;
                    const int ox = static_cast<int>(std::lround(existing.maskOrigin.x));
                    const int oy = static_cast<int>(std::lround(existing.maskOrigin.y));
                    const int pw = em.width;
                    const int ph = em.height;
                    if (ox + pw <= rx0 || ox >= rx1 || oy + ph <= ry0 || oy >= ry1) continue;
                    for (int py = 0; py < ph; ++py) {
                        const int gy = oy + py;
                        if (gy < ry0 || gy >= ry1) continue;
                        const int dy = gy - ry0;
                        const uint8_t* srcRow = em.pixels.data() + static_cast<size_t>(py) * pw * 4;
                        uint8_t* dstRow = roiImg.pixels.data() + static_cast<size_t>(dy) * roiImg.width * 4;
                        for (int px = 0; px < pw; ++px) {
                            const int gx = ox + px;
                            if (gx < rx0 || gx >= rx1) continue;
                            const int dx = gx - rx0;
                            uint8_t a = srcRow[px * 4 + 3];
                            if (a == 0) continue;
                            uint8_t* d = dstRow + dx * 4;
                            if (a == 255) {
                                d[0] = srcRow[px * 4 + 0];
                                d[1] = srcRow[px * 4 + 1];
                                d[2] = srcRow[px * 4 + 2];
                                d[3] = 255;
                            } else {
                                int inv = 255 - a;
                                d[0] = static_cast<uint8_t>(std::min(255, static_cast<int>(srcRow[px * 4 + 0]) + (d[0] * inv + 127) / 255));
                                d[1] = static_cast<uint8_t>(std::min(255, static_cast<int>(srcRow[px * 4 + 1]) + (d[1] * inv + 127) / 255));
                                d[2] = static_cast<uint8_t>(std::min(255, static_cast<int>(srcRow[px * 4 + 2]) + (d[2] * inv + 127) / 255));
                                d[3] = 255;
                            }
                        }
                    }
                }
                if (isBrush) {
                    std::vector<D2D1_POINT_2F> localPts;
                    localPts.reserve(item.pts.size());
                    for (const auto& pt : item.pts) {
                        localPts.push_back(D2D1::Point2F(pt.x - static_cast<float>(rx0), pt.y - static_cast<float>(ry0)));
                    }
                    ok = computeSmartEraseStroke(roiImg, localPts, maskBrushDiameter(item.width) * dpi_,
                                                 patchBuf, outRect);
                } else {
                    D2D1_RECT_F norm = D2D1::RectF(
                        std::min(item.start.x, item.end.x) - static_cast<float>(rx0),
                        std::min(item.start.y, item.end.y) - static_cast<float>(ry0),
                        std::max(item.start.x, item.end.x) - static_cast<float>(rx0),
                        std::max(item.start.y, item.end.y) - static_cast<float>(ry0));
                    ok = computeSmartEraseRect(roiImg, norm, patchBuf, outRect);
                }
                if (ok && !patchBuf.empty()) {
                    OffsetRect(&outRect, rx0, ry0);
                }
            } else {
                if (isBrush) {
                    ok = computeSmartEraseStroke(desktopSnap_, item.pts, maskBrushDiameter(item.width) * dpi_,
                                                 patchBuf, outRect);
                } else {
                    D2D1_RECT_F norm = D2D1::RectF(std::min(item.start.x, item.end.x), std::min(item.start.y, item.end.y),
                                                   std::max(item.start.x, item.end.x), std::max(item.start.y, item.end.y));
                    ok = computeSmartEraseRect(desktopSnap_, norm, patchBuf, outRect);
                }
            }
            if (ok && !patchBuf.empty()) {
                item.maskOrigin = D2D1::Point2F(static_cast<float>(outRect.left), static_cast<float>(outRect.top));
                item.maskImg = std::make_shared<ImageBuffer>(std::move(patchBuf));
            } else {
                item.maskImg.reset();
            }
            return;
        }

        // 白板/黑板模式：按画板底色生成预乘 BGRA 补丁（无需依赖桌面抓屏）
        const uint8_t bgR = (board_ == BoardMode::White) ? 0xF8 : 0x0F;
        const uint8_t bgG = (board_ == BoardMode::White) ? 0xFA : 0x17;
        const uint8_t bgB = (board_ == BoardMode::White) ? 0xFC : 0x2A;
        int ex0 = 0, ey0 = 0, ex1 = 0, ey1 = 0;
        const float brushR = maskBrushDiameter(item.width) * dpi_ * 0.5f;
        if (isBrush) {
            const float pad = brushR + 3.0f;
            float bx0 = item.pts[0].x, bx1 = bx0, by0 = item.pts[0].y, by1 = by0;
            for (const auto& p : item.pts) {
                bx0 = std::min(bx0, p.x); bx1 = std::max(bx1, p.x);
                by0 = std::min(by0, p.y); by1 = std::max(by1, p.y);
            }
            ex0 = std::clamp(static_cast<int>(std::floor(bx0 - pad)), 0, fullW);
            ey0 = std::clamp(static_cast<int>(std::floor(by0 - pad)), 0, fullH);
            ex1 = std::clamp(static_cast<int>(std::ceil(bx1 + pad)), ex0, fullW);
            ey1 = std::clamp(static_cast<int>(std::ceil(by1 + pad)), ey0, fullH);
        } else {
            ex0 = std::clamp(static_cast<int>(std::floor(std::min(item.start.x, item.end.x))), 0, fullW);
            ey0 = std::clamp(static_cast<int>(std::floor(std::min(item.start.y, item.end.y))), 0, fullH);
            ex1 = std::clamp(static_cast<int>(std::ceil(std::max(item.start.x, item.end.x))), ex0, fullW);
            ey1 = std::clamp(static_cast<int>(std::ceil(std::max(item.start.y, item.end.y))), ey0, fullH);
        }
        const int ew = ex1 - ex0;
        const int eh = ey1 - ey0;
        if (ew < 2 || eh < 2) return;
        item.maskOrigin = D2D1::Point2F(static_cast<float>(ex0), static_cast<float>(ey0));
        ImageBuffer patchBuf;
        patchBuf.width = ew;
        patchBuf.height = eh;
        patchBuf.pixels.assign(static_cast<size_t>(ew) * static_cast<size_t>(eh) * 4, 0);
        if (!isBrush) {
            for (int y = 0; y < eh; ++y) {
                uint8_t* row = patchBuf.pixels.data() + static_cast<size_t>(y) * ew * 4;
                for (int x = 0; x < ew; ++x) {
                    row[x * 4 + 0] = bgB;
                    row[x * 4 + 1] = bgG;
                    row[x * 4 + 2] = bgR;
                    row[x * 4 + 3] = 255;
                }
            }
        } else {
            for (int y = 0; y < eh; ++y) {
                uint8_t* row = patchBuf.pixels.data() + static_cast<size_t>(y) * ew * 4;
                D2D1_POINT_2F pt{ static_cast<float>(ex0) + 0.5f, static_cast<float>(ey0 + y) + 0.5f };
                for (int x = 0; x < ew; ++x) {
                    pt.x = static_cast<float>(ex0 + x) + 0.5f;
                    float minD = 1e9f;
                    if (item.pts.size() == 1) {
                        minD = std::hypot(pt.x - item.pts[0].x, pt.y - item.pts[0].y);
                    } else {
                        for (size_t k = 1; k < item.pts.size(); ++k) {
                            minD = std::min(minD, distPointToSegment2D(pt, item.pts[k - 1], item.pts[k]));
                        }
                    }
                    float a = std::clamp((brushR + 1.0f - minD) * 0.5f, 0.0f, 1.0f);
                    if (a > 0.0f) {
                        row[x * 4 + 0] = static_cast<uint8_t>(std::lround(bgB * a));
                        row[x * 4 + 1] = static_cast<uint8_t>(std::lround(bgG * a));
                        row[x * 4 + 2] = static_cast<uint8_t>(std::lround(bgR * a));
                        row[x * 4 + 3] = static_cast<uint8_t>(std::lround(255.0f * a));
                    }
                }
            }
        }
        item.maskImg = std::make_shared<ImageBuffer>(std::move(patchBuf));
        return;
    }

    const int block = std::clamp(static_cast<int>(item.maskStrength * 2.0f + 4.0f), 6, 44);
    const int blurRadius = std::clamp(static_cast<int>(item.maskStrength * 1.4f + 3.0f), 4, 30);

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
            ensureDesktopSnap(false);
        }
    }

    item.maskOrigin = D2D1::Point2F(static_cast<float>(x0), static_cast<float>(y0));
    item.maskScaleX = 1.0f;
    item.maskScaleY = 1.0f;

    if (board_ == BoardMode::Transparent && desktopSnap_.width == fullW && desktopSnap_.height == fullH) {
        if (item.tool == Tool::Mosaic) {
            // 世界像素网格对齐 + 按格子降维存储（1 格子 = 1 像素，省 95%+ 内存；绘制时用最近邻放大，逐像素等价）
            const int gy0 = (y0 / block) * block;
            const int gx0 = (x0 / block) * block;
            const int cols = (x1 - gx0 + block - 1) / block;
            const int rows = (y1 - gy0 + block - 1) / block;
            if (cols <= 0 || rows <= 0) {
                item.maskImg.reset();
                return;
            }
            ImageBuffer gridBuf;
            gridBuf.width = cols;
            gridBuf.height = rows;
            gridBuf.pixels.resize(static_cast<size_t>(cols) * static_cast<size_t>(rows) * 4);
            for (int r = 0; r < rows; ++r) {
                const int gy = gy0 + r * block;
                const int gyEnd = std::min(fullH, gy + block);
                uint8_t* dstRow = gridBuf.pixels.data() + static_cast<size_t>(r) * cols * 4;
                for (int c = 0; c < cols; ++c) {
                    const int gx = gx0 + c * block;
                    const int gxEnd = std::min(fullW, gx + block);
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
                    dstRow[c * 4 + 0] = cnt ? static_cast<uint8_t>(sb / cnt) : 0;
                    dstRow[c * 4 + 1] = cnt ? static_cast<uint8_t>(sg / cnt) : 0;
                    dstRow[c * 4 + 2] = cnt ? static_cast<uint8_t>(sr / cnt) : 0;
                    dstRow[c * 4 + 3] = 255;
                }
            }
            item.maskOrigin = D2D1::Point2F(static_cast<float>(gx0), static_cast<float>(gy0));
            item.maskScaleX = static_cast<float>(block);
            item.maskScaleY = static_cast<float>(block);
            item.maskImg = std::make_shared<ImageBuffer>(std::move(gridBuf));
            return;
        }
        // 高斯模糊：从整屏缓存裁切；尺寸较大时 2x 降采样再模糊，速度提升 4 倍
        ImageBuffer blurBuf = cropImage(desktopSnap_, RECT{ x0, y0, x1, y1 });
        if (blurBuf.empty()) return;
        if (blurBuf.width >= 64 && blurBuf.height >= 64) {
            ImageBuffer half;
            half.width = std::max(2, blurBuf.width / 2);
            half.height = std::max(2, blurBuf.height / 2);
            half.pixels.resize(static_cast<size_t>(half.width) * static_cast<size_t>(half.height) * 4);
            for (int y = 0; y < half.height; ++y) {
                int sy0 = std::min(blurBuf.height - 1, y * 2);
                int sy1 = std::min(blurBuf.height - 1, sy0 + 1);
                const uint8_t* r0 = blurBuf.pixels.data() + static_cast<size_t>(sy0) * blurBuf.width * 4;
                const uint8_t* r1 = blurBuf.pixels.data() + static_cast<size_t>(sy1) * blurBuf.width * 4;
                uint8_t* out = half.pixels.data() + static_cast<size_t>(y) * half.width * 4;
                for (int x = 0; x < half.width; ++x) {
                    int sx0 = std::min(blurBuf.width - 1, x * 2) * 4;
                    int sx1 = std::min(blurBuf.width - 1, x * 2 + 1) * 4;
                    out[x * 4 + 0] = static_cast<uint8_t>((r0[sx0 + 0] + r0[sx1 + 0] + r1[sx0 + 0] + r1[sx1 + 0]) >> 2);
                    out[x * 4 + 1] = static_cast<uint8_t>((r0[sx0 + 1] + r0[sx1 + 1] + r1[sx0 + 1] + r1[sx1 + 1]) >> 2);
                    out[x * 4 + 2] = static_cast<uint8_t>((r0[sx0 + 2] + r0[sx1 + 2] + r1[sx0 + 2] + r1[sx1 + 2]) >> 2);
                    out[x * 4 + 3] = 255;
                }
            }
            applyBoxBlurInPlace(half, std::max(2, blurRadius / 2));
            item.maskScaleX = static_cast<float>(w) / static_cast<float>(half.width);
            item.maskScaleY = static_cast<float>(h) / static_cast<float>(half.height);
            item.maskImg = std::make_shared<ImageBuffer>(std::move(half));
        } else {
            applyBoxBlurInPlace(blurBuf, blurRadius);
            item.maskImg = std::make_shared<ImageBuffer>(std::move(blurBuf));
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
    ImageBuffer gdiBuf;
    if (dc && bmp && bits) {
        HGDIOBJ old = SelectObject(dc, bmp);
        int sx = virtualBounds_.left + x0;
        int sy = virtualBounds_.top + y0;
        if (!BitBlt(dc, 0, 0, w, h, scr, sx, sy, SRCCOPY | CAPTUREBLT)) {
            BitBlt(dc, 0, 0, w, h, scr, sx, sy, SRCCOPY);
        }
        gdiBuf.width = w;
        gdiBuf.height = h;
        gdiBuf.pixels.resize(static_cast<size_t>(w) * h * 4);
        std::memcpy(gdiBuf.pixels.data(), bits, gdiBuf.pixels.size());
        SelectObject(dc, old);
    }
    if (bmp) DeleteObject(bmp);
    if (dc) DeleteDC(dc);
    ReleaseDC(nullptr, scr);
    setCanvasHiddenForCapture(false);

    if (gdiBuf.empty()) return;
    if (item.tool == Tool::Mosaic) {
        applyMosaicInPlace(gdiBuf, block);
    } else if (item.tool == Tool::Blur) {
        applyBoxBlurInPlace(gdiBuf, blurRadius);
    }
    item.maskImg = std::make_shared<ImageBuffer>(std::move(gdiBuf));
}

bool PresenterSession::hasMagnifierItem() const {
    for (const auto& it : items_) {
        if (it.tool == Tool::Magnifier) return true;
    }
    return false;
}

void PresenterSession::releaseDesktopSnap() {
    desktopSnapBrush_.Reset();
    desktopSnapBmp_.Reset();
    desktopSnap_.reset();
    desktopSnapDirty_ = true;
}

void PresenterSession::ensureDesktopSnap(bool needGpuBitmap) {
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

    if (!needGpuBitmap) return;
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

D2D1_SIZE_F PresenterSession::textSizeOf(const PresItem& it) const {
    float fs = it.fontSize * dpi_;
    float w = 24.0f * dpi_, h = fs * 1.2f;
    if (!it.text.empty()) {
        // 与截图侧共用同一份带缓存的度量实现，避免每次命中测试/每帧绘制新建 DWrite 对象
        const D2D1_SIZE_F m = AnnotationDocument::textMetricsFor(it.text, fs, it.bold, it.italic, it.fontFamily);
        if (m.width >= 0.0f) {
            w = std::max(w, m.width);
            h = std::max(h, m.height);
        }
    }
    return D2D1::SizeF(w, h);
}

D2D1_RECT_F PresenterSession::boundsOfItem(const PresItem& it) const {
    switch (it.tool) {
    case Tool::Rect:
    case Tool::Ellipse:
        // 可旋转：返回旋转后 AABB；命中判定另走「逆旋转回局部」，不用这个框判边框
        return rotatedRectAabb(makeNormRectF(it.start, it.end), it.textAngle);
    case Tool::Mosaic:
    case Tool::Blur:
    case Tool::SmartErase:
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
    case Tool::Triangle: {
        // 三角形可编辑多角形：pts 为完整顶点序列，包围盒纳入全部顶点（不能走遮挡笔刷半径逻辑）
        const auto v = triangleVertices(it.start, it.end, it.pts);
        float x0 = v[0].x, x1 = x0, y0 = v[0].y, y1 = y0;
        for (const auto& q : v) {
            x0 = std::min(x0, q.x); x1 = std::max(x1, q.x);
            y0 = std::min(y0, q.y); y1 = std::max(y1, q.y);
        }
        const float pad = std::max(14.0f * dpi_, it.width * dpi_ + 12.0f * dpi_);
        return D2D1::RectF(x0 - pad, y0 - pad, x1 + pad, y1 + pad);
    }
    case Tool::Line: {
        // 中间锚点可能落在起终点连线之外，包围盒纳入整条实际路径
        const auto anchors = lineAnchorPoints(it.start, it.end, it.pts);
        const auto path = lineSamplePoints(anchors, it.arrowKind == ArrowKind::Curved);
        float x0 = path[0].x, x1 = x0, y0 = path[0].y, y1 = y0;
        for (const auto& q : path) {
            x0 = std::min(x0, q.x); x1 = std::max(x1, q.x);
            y0 = std::min(y0, q.y); y1 = std::max(y1, q.y);
        }
        const float pad = std::max(14.0f * dpi_, it.width * dpi_ + 12.0f * dpi_);
        return D2D1::RectF(x0 - pad, y0 - pad, x1 + pad, y1 + pad);
    }
    case Tool::Arrow: {
        // 折线/曲线的中间点可能落在起终点连线之外，包围盒必须纳入
        const D2D1_POINT_2F m = arrowMidPoint(it.start, it.end, it.arrowMid, it.arrowKind);
        const float pad = std::max(14.0f * dpi_, it.width * dpi_ + 12.0f * dpi_);
        return D2D1::RectF(std::min({ it.start.x, it.end.x, m.x }) - pad,
                           std::min({ it.start.y, it.end.y, m.y }) - pad,
                           std::max({ it.start.x, it.end.x, m.x }) + pad,
                           std::max({ it.start.y, it.end.y, m.y }) + pad);
    }
    case Tool::Distance: {
        D2D1_RECT_F r = D2D1::RectF(std::min(it.start.x, it.end.x), std::min(it.start.y, it.end.y),
                                    std::max(it.start.x, it.end.x), std::max(it.start.y, it.end.y));
        float mx = (it.start.x + it.end.x) * 0.5f;
        float my = (it.start.y + it.end.y) * 0.5f;
        float pad = std::max(12.0f * dpi_, it.width * dpi_ * 2.0f + 8.0f * dpi_);
        r.left   = std::min(r.left - pad,   mx - 34.0f * dpi_);
        r.right  = std::max(r.right + pad,  mx + 34.0f * dpi_);
        r.top    = std::min(r.top - pad,    my - 14.0f * dpi_);
        r.bottom = std::max(r.bottom + pad, my + 14.0f * dpi_);
        return r;
    }
    case Tool::Angle: {
        // 弧柄拉远后可能落在三端点之外，包围盒纳入它，否则选中框/整体缩放手柄错位
        const D2D1_POINT_2F arcH = angleArcHandlePos(it.start, it.end, it.angleEnd,
                                                       it.angleRange, dpi_, it.angleArcR);
        float x0 = std::min({ it.start.x, it.end.x, it.angleEnd.x, arcH.x });
        float x1 = std::max({ it.start.x, it.end.x, it.angleEnd.x, arcH.x });
        float y0 = std::min({ it.start.y, it.end.y, it.angleEnd.y, arcH.y });
        float y1 = std::max({ it.start.y, it.end.y, it.angleEnd.y, arcH.y });
        float pad = std::max(14.0f * dpi_, it.width * dpi_ * 2.0f + 10.0f * dpi_);
        return D2D1::RectF(x0 - pad, y0 - pad, x1 + pad, y1 + pad);
    }
    case Tool::Magnifier: {
        if (it.magnifierRect) {
            D2D1_RECT_F norm = D2D1::RectF(std::min(it.start.x, it.end.x), std::min(it.start.y, it.end.y),
                                           std::max(it.start.x, it.end.x), std::max(it.start.y, it.end.y));
            float cx = (norm.left + norm.right) * 0.5f;
            float cy = (norm.top + norm.bottom) * 0.5f;
            float hw = std::max(16.0f * dpi_, (norm.right - norm.left) * 0.5f);
            float hh = std::max(14.0f * dpi_, (norm.bottom - norm.top) * 0.5f);
            return D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh);
        }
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
        float r = std::clamp((11.0f + it.width * 1.15f) * dpi_, 12.0f * dpi_, 57.0f * dpi_);
        return D2D1::RectF(it.start.x - r, it.start.y - r, it.start.x + r, it.start.y + r);
    }
    case Tool::Text: {
        auto sz = textSizeOf(it);
        return rotatedRectAabb(D2D1::RectF(it.start.x, it.start.y,
                                           it.start.x + sz.width, it.start.y + sz.height),
                               it.textAngle);
    }
    default:
        return D2D1::RectF(0, 0, 0, 0);
    }
}

int PresenterSession::hitTestItem(POINT localPt) const {
    D2D1_POINT_2F pt{ static_cast<float>(localPt.x), static_cast<float>(localPt.y) };
    const float baseTol = 6.0f * dpi_;
    for (int i = static_cast<int>(items_.size()) - 1; i >= 0; --i) {
        const auto& it = items_[i];
        const float tol = std::max(baseTol, it.width * dpi_ * 0.5f + 5.0f * dpi_);
        switch (it.tool) {
        case Tool::Rect: {
            const auto r = makeNormRectF(it.start, it.end);
            const D2D1_POINT_2F q = toLocalPoint(pt, rectCenterF(r), it.textAngle);
            bool inOuter = q.x >= r.left - tol && q.x <= r.right + tol &&
                           q.y >= r.top - tol && q.y <= r.bottom + tol;
            bool inInner = q.x >= r.left + tol && q.x <= r.right - tol &&
                           q.y >= r.top + tol && q.y <= r.bottom - tol;
            if (inOuter && !inInner) return i;
            break;
        }
        case Tool::Ellipse: {
            const auto r = makeNormRectF(it.start, it.end);
            const float cx = (r.left + r.right) * 0.5f;
            const float cy = (r.top + r.bottom) * 0.5f;
            const float rx = std::max(1.0f, (r.right - r.left) * 0.5f);
            const float ry = std::max(1.0f, (r.bottom - r.top) * 0.5f);
            const D2D1_POINT_2F q = toLocalPoint(pt, D2D1::Point2F(cx, cy), it.textAngle);
            const float norm = std::hypot((q.x - cx) / rx, (q.y - cy) / ry);
            const float tolNorm = tol / std::min(rx, ry);
            if (std::abs(norm - 1.0f) <= std::max(0.14f, tolNorm)) return i;
            break;
        }
        case Tool::Triangle: {
            // 按闭合多边形逐段判定（含末顶点→首顶点），多角形任意边都能点中
            const auto v = triangleVertices(it.start, it.end, it.pts);
            const float ttol = std::max(tol, it.width * dpi_ + 4.0f * dpi_);
            for (size_t k = 0; k < v.size(); ++k) {
                if (distPointToSegment2D(pt, v[k], v[(k + 1) % v.size()]) <= ttol) return i;
            }
            break;
        }
        case Tool::Line: {
            // 按实际路径逐段判定：多锚点折线 / 平滑曲线都能点中
            const auto anchors = lineAnchorPoints(it.start, it.end, it.pts);
            const auto path = lineSamplePoints(anchors, it.arrowKind == ArrowKind::Curved);
            const float ltol = std::max(tol, it.width * dpi_ + 4.0f * dpi_);
            for (size_t k = 1; k < path.size(); ++k) {
                if (distPointToSegment2D(pt, path[k - 1], path[k]) <= ltol) return i;
            }
            break;
        }
        case Tool::Arrow: {
            // 按实际路径采样逐段判定：折线走两段、曲线走贝塞尔采样
            const float atol = std::max(tol, it.width * dpi_ + 4.0f * dpi_);
            const D2D1_POINT_2F m = arrowMidPoint(it.start, it.end, it.arrowMid, it.arrowKind);
            const std::vector<D2D1_POINT_2F> path = arrowPathPoints(it.start, it.end, m, it.arrowKind);
            for (size_t k = 1; k < path.size(); ++k) {
                if (distPointToSegment2D(pt, path[k - 1], path[k]) <= atol) return i;
            }
            break;
        }
        case Tool::Distance: {
            const float sw = it.width * dpi_;
            if (distPointToSegment2D(pt, it.start, it.end) <= std::max(tol, sw + 6.0f * dpi_)) return i;
            float len = std::hypot(it.end.x - it.start.x, it.end.y - it.start.y);
            std::wstring lbl = formatDistanceLabel(len, it.distUnit, it.distDecimals, it.distHasCustom, it.distCustomValue);
            D2D1_RECT_F tr = AnnotationDocument::distanceLabelRect(it.start, it.end, sw, lbl, dpi_);
            if (pt.x >= tr.left && pt.x <= tr.right && pt.y >= tr.top && pt.y <= tr.bottom) {
                return i;
            }
            break;
        }
        case Tool::Angle: {
            const float sw = it.width * dpi_;
            const float atol = std::max(tol, sw + 6.0f * dpi_);
            if (distPointToSegment2D(pt, it.start, it.end) <= atol ||
                distPointToSegment2D(pt, it.start, it.angleEnd) <= atol) {
                return i;
            }
            // 弧半径与绘制共用一份 helper（用户拖过弧柄后按记录值）
            const float arcR = angleArcRadius(it.start, it.end, it.angleEnd, dpi_, it.angleArcR);
            float dv = std::hypot(pt.x - it.start.x, pt.y - it.start.y);
            if (dv <= arcR + 28.0f * dpi_ && dv >= std::max(4.0f * dpi_, arcR - 10.0f * dpi_)) {
                return i;
            }
            break;
        }
        case Tool::Pen:
        case Tool::Highlighter: {
            float ptol = (it.tool == Tool::Highlighter) ? std::max(8.0f * dpi_, it.width * dpi_ * 1.5f + 4.0f * dpi_) : tol;
            for (size_t k = 1; k < it.pts.size(); ++k) {
                if (distPointToSegment2D(pt, it.pts[k - 1], it.pts[k]) <= ptol) return i;
            }
            break;
        }
        case Tool::Magnifier: {
            if (it.magnifierRect) {
                auto r = boundsOfItem(it);
                float pad = 4.0f * dpi_;
                if (pt.x >= r.left - pad && pt.x <= r.right + pad &&
                    pt.y >= r.top - pad && pt.y <= r.bottom + pad) return i;
                break;
            }
            float cx = (it.start.x + it.end.x) * 0.5f;
            float cy = (it.start.y + it.end.y) * 0.5f;
            float r = std::max(18.0f * dpi_, std::max(std::abs(it.end.x - it.start.x), std::abs(it.end.y - it.start.y)) * 0.5f);
            if (std::hypot(pt.x - cx, pt.y - cy) <= r + 4.0f * dpi_) return i;
            break;
        }
        case Tool::Mosaic:
        case Tool::Blur:
        case Tool::SmartErase: {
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
            if (it.tool == Tool::Text && it.textAngle != 0.0f) {
                // 旋转后按文字自身局部矩形判定：把点逆旋转回未旋转坐标系，避免外接框误命中
                auto sz = textSizeOf(it);
                D2D1_RECT_F lr = D2D1::RectF(it.start.x, it.start.y,
                                             it.start.x + sz.width, it.start.y + sz.height);
                D2D1_POINT_2F c{ (lr.left + lr.right) * 0.5f, (lr.top + lr.bottom) * 0.5f };
                D2D1_POINT_2F q = rotateAroundPoint(D2D1::Point2F(pt.x, pt.y), c, -it.textAngle);
                if (q.x >= lr.left - pad && q.x <= lr.right + pad && q.y >= lr.top - pad && q.y <= lr.bottom + pad) return i;
            } else if (pt.x >= r.left - pad && pt.x <= r.right + pad && pt.y >= r.top - pad && pt.y <= r.bottom + pad) {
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
    it.angleEnd.x += dx; it.angleEnd.y += dy;
    it.arrowMid.x += dx; it.arrowMid.y += dy;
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
        D2D1_POINT_2F c{ (x0 + x1) * 0.5f, (y0 + y1) * 0.5f };
        D2D1_POINT_2F q = rotateAroundPoint(D2D1::Point2F(static_cast<float>(localPt.x), static_cast<float>(localPt.y)),
                                            c, -it.textAngle);
        if (q.x >= x0 && q.x <= x1 && q.y >= y0 && q.y <= y1) {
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

D2D1_RECT_F PresenterSession::activeTextLocalRect() const {
    // 与 PresenterSession::drawItem(Text) 的旋转框使用同一套文字尺寸，保证双击进入/退出编辑不跳动
    PresItem tmp;
    tmp.text = textBuf_;
    tmp.fontSize = activeFontSize_;
    tmp.bold = activeBold_;
    tmp.italic = activeItalic_;
    tmp.fontFamily = activeFontFamily_;
    D2D1_SIZE_F sz = textSizeOf(tmp);
    return D2D1::RectF(textPos_.x, textPos_.y, textPos_.x + sz.width, textPos_.y + sz.height);
}

D2D1_POINT_2F PresenterSession::activeTextLocalPoint(D2D1_POINT_2F worldPt) const {
    return toLocalPoint(worldPt, rectCenterF(activeTextLocalRect()), textEditAngle_);
}

D2D1_POINT_2F PresenterSession::activeTextWorldPoint(D2D1_POINT_2F localPt) const {
    return toWorldPoint(localPt, rectCenterF(activeTextLocalRect()), textEditAngle_);
}

size_t PresenterSession::hitTestActiveTextPos(POINT localPt) const {
    // 旋转编辑态：先把世界坐标点逆旋转回文字局部坐标系再命中字符
    if (textEditAngle_ != 0.0f) {
        D2D1_POINT_2F q = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(localPt.x), static_cast<float>(localPt.y)));
        localPt = POINT{ static_cast<LONG>(std::lround(q.x)), static_cast<LONG>(std::lround(q.y)) };
    }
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
    // 系统 IME 组词窗使用屏幕坐标，不随 D2D transform 旋转，需把局部光标点转成世界坐标
    D2D1_POINT_2F caretW = activeTextWorldPoint(D2D1::Point2F(cx, cy));
    COMPOSITIONFORM cf{};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos = POINT{ static_cast<LONG>(std::lround(caretW.x)), static_cast<LONG>(std::lround(caretW.y)) };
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
    registerPassHotkey(false);
    textEditIdx_ = editIdx;
    textSelecting_ = false;
    textDraggingBox_ = false;
    textResizingBox_ = false;
    textBlinkBase_ = GetTickCount64();
    lastBlinkPhase_ = 0;

    if (editIdx >= 0 && editIdx < static_cast<int>(items_.size()) && items_[editIdx].tool == Tool::Text) {
        const auto& it = items_[editIdx];
        textPos_ = it.start;
        textBuf_ = it.text;
        colorFor(Tool::Text) = it.colorRgb;
        activeFontSize_ = it.fontSize;
        activeFontFamily_ = it.fontFamily.empty() ? L"Microsoft YaHei UI" : it.fontFamily;
        activeBold_ = it.bold;
        activeItalic_ = it.italic;
        activeOutline_ = it.outline;
        activeOutlineColor_ = it.outlineColorRgb;
        activeOutlineWidth_ = it.outlineWidth;
        textEditAngle_ = it.textAngle;
    } else {
        textEditIdx_ = -1;
        textEditAngle_ = 0.0f;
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
    if (save && hasNonSpace) {
        pushUndo();
        PresItem it;
        it.tool = Tool::Text;
        it.colorRgb = colorFor(Tool::Text);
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
        it.textAngle = textEditAngle_;
        if (textEditIdx_ >= 0 && textEditIdx_ < static_cast<int>(items_.size())) {
            items_[textEditIdx_] = std::move(it);
        } else {
            items_.push_back(std::move(it));
        }
    } else if (save && !hasNonSpace && textEditIdx_ >= 0 && textEditIdx_ < static_cast<int>(items_.size())) {
        // 清空已有文字即删除该图元
        pushUndo();
        items_.erase(items_.begin() + textEditIdx_);
    }

    textEditing_ = false;
    registerPassHotkey(true);
    textEditIdx_ = -1;
    textBuf_.clear();
    textCaret_ = textAnchor_ = 0;
    textSelecting_ = false;
    textDraggingBox_ = false;
    textResizingBox_ = false;
    selectedItem_ = -1;
    hoverItem_ = -1;
    layoutSubBar();
    dirty_ = true;
    renderCanvas();
    if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
}

void PresenterSession::beginDistEdit(int itemIdx, bool inBar) {
    if (textEditing_) commitTextEdit(true);
    if (distEditing_) commitDistEdit(true);

    if (itemIdx >= 0 && itemIdx < static_cast<int>(items_.size()) &&
        items_[itemIdx].tool == Tool::Distance) {
        selectedItem_ = itemIdx;
        distEditIdx_ = itemIdx;
        const auto& it = items_[itemIdx];
        if (it.distHasCustom) {
            distEditBuf_ = formatDistanceShortNumber(it.distCustomValue);
        } else {
            float len = std::hypot(it.end.x - it.start.x, it.end.y - it.start.y);
            distEditBuf_ = formatDistanceNumber(len, it.distUnit, it.distDecimals, false, 0.0);
        }
    } else {
        distEditIdx_ = -1;
        distEditBuf_ = activeDistHasCustom_ ? formatDistanceShortNumber(activeDistCustomVal_) : L"";
    }
    distEditing_ = true;
    distEditInBar_ = inBar;
    distEditAnchor_ = 0;
    distEditCaret_ = distEditBuf_.size();
    distEditSelecting_ = false;
    distBlinkBase_ = GetTickCount64();
    lastDistBlinkPhase_ = 0;
    registerPassHotkey(false);
    layoutSubBar();
    if (canvasHwnd_) {
        SetForegroundWindow(canvasHwnd_);
        SetFocus(canvasHwnd_);
        SendMessageW(canvasHwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(canvasHwnd_), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
    dirty_ = true;
    renderCanvas();
    if (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) {
        InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
    }
}

void PresenterSession::commitDistEdit(bool apply) {
    if (!distEditing_) return;
    if (apply) {
        bool nextHas = false;
        double nextVal = 0.0;
        if (parseDistanceCustomInput(distEditBuf_, nextHas, nextVal)) {
            if (distEditIdx_ >= 0 && distEditIdx_ < static_cast<int>(items_.size()) &&
                items_[distEditIdx_].tool == Tool::Distance) {
                const auto& cur = items_[distEditIdx_];
                if (cur.distHasCustom != nextHas || (nextHas && std::fabs(cur.distCustomValue - nextVal) > 1e-9)) {
                    pushUndo();
                    items_[distEditIdx_].distHasCustom = nextHas;
                    items_[distEditIdx_].distCustomValue = nextVal;
                }
            } else {
                activeDistHasCustom_ = nextHas;
                activeDistCustomVal_ = nextVal;
            }
        }
    }
    if (distEditSelecting_) {
        distEditSelecting_ = false;
        if (GetCapture() == canvasHwnd_) ReleaseCapture();
    }
    distEditing_ = false;
    distEditInBar_ = false;
    distEditIdx_ = -1;
    distEditBuf_.clear();
    distEditCaret_ = 0;
    distEditAnchor_ = 0;
    if (!textEditing_) registerPassHotkey(true);
    if (canvasHwnd_) {
        SendMessageW(canvasHwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(canvasHwnd_), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
    dirty_ = true;
    renderCanvas();
    if (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) {
        InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
    }
}

bool PresenterSession::deleteDistSelection() {
    size_t a = std::min(distEditAnchor_, distEditCaret_);
    size_t b = std::max(distEditAnchor_, distEditCaret_);
    if (b > a && b <= distEditBuf_.size()) {
        distEditBuf_.erase(a, b - a);
        distEditAnchor_ = distEditCaret_ = a;
        return true;
    }
    return false;
}

bool PresenterSession::handleDistEditKey(WPARAM wp, bool ctrl, bool shift) {
    if (!distEditing_) return false;
    auto refresh = [&]() {
        distBlinkBase_ = GetTickCount64();
        dirty_ = true;
        renderCanvas();
        if (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) {
            InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
        }
    };
    if (wp == VK_RETURN) {
        commitDistEdit(true);
        return true;
    }
    if (wp == VK_ESCAPE) {
        commitDistEdit(false);
        return true;
    }
    if (ctrl && wp == 'A') {
        distEditAnchor_ = 0;
        distEditCaret_ = distEditBuf_.size();
        refresh();
        return true;
    }
    if (ctrl && (wp == 'C' || wp == 'X')) {
        size_t a = std::min(distEditAnchor_, distEditCaret_);
        size_t b = std::max(distEditAnchor_, distEditCaret_);
        if (b > a && b <= distEditBuf_.size()) {
            copyTextToClipboard(canvasHwnd_, distEditBuf_.substr(a, b - a));
            if (wp == 'X') {
                deleteDistSelection();
                refresh();
            }
        }
        return true;
    }
    if (ctrl && wp == 'V') {
        if (OpenClipboard(canvasHwnd_)) {
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
                if (const auto* s = static_cast<const wchar_t*>(GlobalLock(h))) {
                    deleteDistSelection();
                    for (const wchar_t* p = s; *p && distEditBuf_.size() < 16; ++p) {
                        wchar_t c = *p;
                        if (c >= L'０' && c <= L'９') c = static_cast<wchar_t>(L'0' + (c - L'０'));
                        if (c == L'。' || c == L'．') c = L'.';
                        if (c == L'－') c = L'-';
                        if ((c >= L'0' && c <= L'9') ||
                            (c == L'.' && distEditBuf_.find(L'.') == std::wstring::npos) ||
                            (c == L'-' && distEditCaret_ == 0 && distEditBuf_.find(L'-') == std::wstring::npos)) {
                            distEditBuf_.insert(distEditBuf_.begin() + distEditCaret_, c);
                            ++distEditCaret_;
                        }
                    }
                    distEditAnchor_ = distEditCaret_;
                    GlobalUnlock(h);
                }
            }
            CloseClipboard();
        }
        refresh();
        return true;
    }
    if (wp == VK_BACK) {
        if (!deleteDistSelection() && distEditCaret_ > 0 && !distEditBuf_.empty()) {
            distEditBuf_.erase(distEditCaret_ - 1, 1);
            --distEditCaret_;
            distEditAnchor_ = distEditCaret_;
        }
        refresh();
        return true;
    }
    if (wp == VK_DELETE) {
        if (!deleteDistSelection() && distEditCaret_ < distEditBuf_.size()) {
            distEditBuf_.erase(distEditCaret_, 1);
        }
        refresh();
        return true;
    }
    if (wp == VK_LEFT) {
        if (!shift && distEditAnchor_ != distEditCaret_) {
            distEditCaret_ = distEditAnchor_ = std::min(distEditAnchor_, distEditCaret_);
        } else if (distEditCaret_ > 0) {
            --distEditCaret_;
            if (!shift) distEditAnchor_ = distEditCaret_;
        }
        refresh();
        return true;
    }
    if (wp == VK_RIGHT) {
        if (!shift && distEditAnchor_ != distEditCaret_) {
            distEditCaret_ = distEditAnchor_ = std::max(distEditAnchor_, distEditCaret_);
        } else if (distEditCaret_ < distEditBuf_.size()) {
            ++distEditCaret_;
            if (!shift) distEditAnchor_ = distEditCaret_;
        }
        refresh();
        return true;
    }
    if (wp == VK_HOME) {
        distEditCaret_ = 0;
        if (!shift) distEditAnchor_ = distEditCaret_;
        refresh();
        return true;
    }
    if (wp == VK_END) {
        distEditCaret_ = distEditBuf_.size();
        if (!shift) distEditAnchor_ = distEditCaret_;
        refresh();
        return true;
    }
    return true;
}

bool PresenterSession::handleDistEditChar(wchar_t ch) {
    if (!distEditing_) return false;
    if (ch == L'\r' || ch == L'\n') {
        commitDistEdit(true);
        return true;
    }
    if (ch == L'\b' || ch < 0x20) return true;
    if (ch >= L'０' && ch <= L'９') ch = static_cast<wchar_t>(L'0' + (ch - L'０'));
    if (ch == L'。' || ch == L'．') ch = L'.';
    if (ch == L'－') ch = L'-';

    const bool isDigit = (ch >= L'0' && ch <= L'9');
    const bool isDot = (ch == L'.');
    const bool isMinus = (ch == L'-');
    if (!isDigit && !isDot && !isMinus) return true;

    const bool hadSel = (distEditAnchor_ != distEditCaret_);
    size_t selA = std::min(distEditAnchor_, distEditCaret_);
    size_t selB = std::max(distEditAnchor_, distEditCaret_);
    std::wstring preview = hadSel ? (distEditBuf_.substr(0, selA) + distEditBuf_.substr(selB)) : distEditBuf_;
    size_t insertPos = hadSel ? selA : distEditCaret_;
    if (preview.size() >= 16) return true;
    if (isDot && preview.find(L'.') != std::wstring::npos) return true;
    if (isMinus && (insertPos != 0 || preview.find(L'-') != std::wstring::npos)) return true;

    if (hadSel) deleteDistSelection();
    distEditBuf_.insert(distEditBuf_.begin() + distEditCaret_, ch);
    ++distEditCaret_;
    distEditAnchor_ = distEditCaret_;
    distBlinkBase_ = GetTickCount64();
    dirty_ = true;
    renderCanvas();
    if (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) {
        InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
    }
    return true;
}

int PresenterSession::findWatermarkItem() const {
    for (int i = static_cast<int>(items_.size()) - 1; i >= 0; --i) {
        if (items_[i].tool == Tool::Watermark) return i;
    }
    return -1;
}

int PresenterSession::ensureWatermarkItem(bool pushUndoFirst) {
    int wi = findWatermarkItem();
    if (wi >= 0) return wi;
    if (pushUndoFirst) pushUndo();
    PresItem a;
    a.tool = Tool::Watermark;
    a.text = activeWmText_.empty() ? std::wstring(L"YGShot") : activeWmText_;
    a.colorRgb = activeWmColor_;
    a.fontFamily = activeWmFontFamily_.empty() ? std::wstring(L"Microsoft YaHei UI") : activeWmFontFamily_;
    a.fontSize = activeWmFontSize_;
    a.watermarkAngle = activeWmAngle_;
    a.watermarkOpacity = activeWmOpacity_;
    items_.push_back(std::move(a));
    return static_cast<int>(items_.size()) - 1;
}

void PresenterSession::syncWatermarkToItems(bool pushUndoFirst) {
    int wi = findWatermarkItem();
    if (wi < 0) {
        wi = ensureWatermarkItem(pushUndoFirst);
        return;
    }
    if (pushUndoFirst) pushUndo();
    auto& a = items_[wi];
    a.text = activeWmText_;
    a.colorRgb = activeWmColor_;
    a.fontFamily = activeWmFontFamily_.empty() ? std::wstring(L"Microsoft YaHei UI") : activeWmFontFamily_;
    a.fontSize = activeWmFontSize_;
    a.watermarkAngle = activeWmAngle_;
    a.watermarkOpacity = activeWmOpacity_;
}

void PresenterSession::applyWmAngleFromX(int x) {
    int span = rectW(wmAngleTrack_);
    if (span <= 1) return;
    float t = std::clamp(static_cast<float>(x - wmAngleTrack_.left) / static_cast<float>(span), 0.0f, 1.0f);
    activeWmAngle_ = std::round(-180.0f + t * 360.0f);
    bool needUndo = !sliderUndoPushed_;
    if (needUndo) sliderUndoPushed_ = true;
    syncWatermarkToItems(needUndo);
    dirty_ = true;
    renderCanvas();
    if (outlineBarHwnd_) InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
}

void PresenterSession::applyWmOpacityFromX(int x) {
    int span = rectW(wmOpacityTrack_);
    if (span <= 1) return;
    float t = std::clamp(static_cast<float>(x - wmOpacityTrack_.left) / static_cast<float>(span), 0.0f, 1.0f);
    float pct = std::round(5.0f + t * 95.0f);
    activeWmOpacity_ = std::clamp(pct * 0.01f, 0.05f, 1.0f);
    bool needUndo = !sliderUndoPushed_;
    if (needUndo) sliderUndoPushed_ = true;
    syncWatermarkToItems(needUndo);
    dirty_ = true;
    renderCanvas();
    if (outlineBarHwnd_) InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
}

void PresenterSession::updateWmImePos() {
    if (!wmEditing_ || !canvasHwnd_ || !subBarHwnd_) return;
    RECT subScr{};
    GetWindowRect(subBarHwnd_, &subScr);
    RECT boxRc{};
    for (const auto& b : subBtns_) {
        if (b.id == SubBtnId::WatermarkText) {
            boxRc = b.rc;
            break;
        }
    }
    POINT pt{ subScr.left + boxRc.left - virtualBounds_.left + px(6.0f),
              subScr.top + boxRc.bottom - virtualBounds_.top + px(2.0f) };
    if (HIMC himc = ImmGetContext(canvasHwnd_)) {
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = pt;
        ImmSetCompositionWindow(himc, &cf);
        ImmReleaseContext(canvasHwnd_, himc);
    }
}

void PresenterSession::beginWmTextEdit() {
    if (textEditing_) commitTextEdit(true);
    if (distEditing_) commitDistEdit(true);
    if (wmEditing_) return;
    wmEditing_ = true;
    wmEditBuf_ = activeWmText_;
    wmImeComp_.clear();
    wmEditAnchor_ = 0;
    wmEditCaret_ = wmEditBuf_.size();
    wmBlinkBase_ = GetTickCount64();
    lastWmBlinkPhase_ = 0;
    registerPassHotkey(false);
    if (canvasHwnd_) {
        SetForegroundWindow(canvasHwnd_);
        SetFocus(canvasHwnd_);
    }
    updateWmImePos();
    if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) {
        InvalidateRect(subBarHwnd_, nullptr, FALSE);
    }
}

void PresenterSession::commitWmTextEdit(bool apply) {
    if (!wmEditing_) return;
    wmEditing_ = false;
    wmImeComp_.clear();
    if (apply) {
        std::wstring trimmed = wmEditBuf_;
        while (!trimmed.empty() && (trimmed.back() == L' ' || trimmed.back() == L'\t')) trimmed.pop_back();
        size_t p0 = 0;
        while (p0 < trimmed.size() && (trimmed[p0] == L' ' || trimmed[p0] == L'\t')) ++p0;
        trimmed = trimmed.substr(p0);
        if (trimmed.empty()) trimmed = L"YGShot";
        if (trimmed != activeWmText_) {
            activeWmText_ = trimmed;
            syncWatermarkToItems(true);
        } else {
            syncWatermarkToItems(false);
        }
    }
    wmEditBuf_.clear();
    wmEditCaret_ = wmEditAnchor_ = 0;
    if (!textEditing_ && !distEditing_) registerPassHotkey(true);
    dirty_ = true;
    renderCanvas();
    if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) {
        InvalidateRect(subBarHwnd_, nullptr, FALSE);
    }
}

bool PresenterSession::deleteWmSelection() {
    size_t a = std::min(wmEditAnchor_, wmEditCaret_);
    size_t b = std::max(wmEditAnchor_, wmEditCaret_);
    if (b > a && b <= wmEditBuf_.size()) {
        wmEditBuf_.erase(a, b - a);
        wmEditAnchor_ = wmEditCaret_ = a;
        return true;
    }
    return false;
}

void PresenterSession::insertWmEditText(const std::wstring& s) {
    if (s.empty()) return;
    deleteWmSelection();
    constexpr size_t kMaxLen = 40;
    for (wchar_t ch : s) {
        if (ch == L'\r' || ch == L'\n') continue;
        if (wmEditBuf_.size() >= kMaxLen) break;
        wmEditBuf_.insert(wmEditBuf_.begin() + wmEditCaret_, ch);
        ++wmEditCaret_;
    }
    wmEditAnchor_ = wmEditCaret_;
}

bool PresenterSession::handleWmEditKey(WPARAM wp, bool ctrl, bool shift) {
    if (!wmEditing_) return false;
    auto refreshLive = [&]() {
        wmBlinkBase_ = GetTickCount64();
        int wi = findWatermarkItem();
        if (wi >= 0 && !wmEditBuf_.empty()) {
            items_[wi].text = wmEditBuf_;
        }
        dirty_ = true;
        renderCanvas();
        if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) {
            InvalidateRect(subBarHwnd_, nullptr, FALSE);
        }
    };
    if (wp == VK_RETURN) { commitWmTextEdit(true); return true; }
    if (wp == VK_ESCAPE) {
        int wi = findWatermarkItem();
        if (wi >= 0) items_[wi].text = activeWmText_;
        commitWmTextEdit(false);
        return true;
    }
    if (ctrl && wp == 'A') {
        wmEditAnchor_ = 0;
        wmEditCaret_ = wmEditBuf_.size();
        refreshLive();
        return true;
    }
    if (ctrl && (wp == 'C' || wp == 'X')) {
        size_t a = std::min(wmEditAnchor_, wmEditCaret_);
        size_t b = std::max(wmEditAnchor_, wmEditCaret_);
        if (b > a && b <= wmEditBuf_.size()) {
            copyTextToClipboard(canvasHwnd_, wmEditBuf_.substr(a, b - a));
            if (wp == 'X') { deleteWmSelection(); refreshLive(); }
        }
        return true;
    }
    if (ctrl && wp == 'V') {
        if (OpenClipboard(canvasHwnd_)) {
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
                if (const auto* s = static_cast<const wchar_t*>(GlobalLock(h))) {
                    insertWmEditText(s);
                    GlobalUnlock(h);
                }
            }
            CloseClipboard();
        }
        refreshLive();
        return true;
    }
    if (wp == VK_BACK) {
        if (!deleteWmSelection() && wmEditCaret_ > 0 && !wmEditBuf_.empty()) {
            size_t delLen = (wmEditCaret_ >= 2 && wmEditBuf_[wmEditCaret_ - 1] >= 0xDC00 &&
                             wmEditBuf_[wmEditCaret_ - 1] <= 0xDFFF) ? 2 : 1;
            wmEditBuf_.erase(wmEditCaret_ - delLen, delLen);
            wmEditCaret_ -= delLen;
            wmEditAnchor_ = wmEditCaret_;
        }
        refreshLive();
        return true;
    }
    if (wp == VK_DELETE) {
        if (!deleteWmSelection() && wmEditCaret_ < wmEditBuf_.size()) {
            size_t delLen = (wmEditBuf_[wmEditCaret_] >= 0xD800 && wmEditBuf_[wmEditCaret_] <= 0xDBFF &&
                             wmEditCaret_ + 1 < wmEditBuf_.size()) ? 2 : 1;
            wmEditBuf_.erase(wmEditCaret_, delLen);
        }
        refreshLive();
        return true;
    }
    if (wp == VK_LEFT) {
        if (!shift && wmEditAnchor_ != wmEditCaret_) {
            wmEditCaret_ = wmEditAnchor_ = std::min(wmEditAnchor_, wmEditCaret_);
        } else if (wmEditCaret_ > 0) {
            --wmEditCaret_;
            if (wmEditCaret_ > 0 && wmEditBuf_[wmEditCaret_] >= 0xDC00 && wmEditBuf_[wmEditCaret_] <= 0xDFFF) --wmEditCaret_;
            if (!shift) wmEditAnchor_ = wmEditCaret_;
        }
        refreshLive();
        return true;
    }
    if (wp == VK_RIGHT) {
        if (!shift && wmEditAnchor_ != wmEditCaret_) {
            wmEditCaret_ = wmEditAnchor_ = std::max(wmEditAnchor_, wmEditCaret_);
        } else if (wmEditCaret_ < wmEditBuf_.size()) {
            wmEditCaret_ += (wmEditBuf_[wmEditCaret_] >= 0xD800 && wmEditBuf_[wmEditCaret_] <= 0xDBFF &&
                             wmEditCaret_ + 1 < wmEditBuf_.size()) ? 2 : 1;
            if (!shift) wmEditAnchor_ = wmEditCaret_;
        }
        refreshLive();
        return true;
    }
    if (wp == VK_HOME) {
        wmEditCaret_ = 0;
        if (!shift) wmEditAnchor_ = wmEditCaret_;
        refreshLive();
        return true;
    }
    if (wp == VK_END) {
        wmEditCaret_ = wmEditBuf_.size();
        if (!shift) wmEditAnchor_ = wmEditCaret_;
        refreshLive();
        return true;
    }
    return true;
}

bool PresenterSession::handleWmEditChar(wchar_t ch) {
    if (!wmEditing_) return false;
    if (ch == L'\r' || ch == L'\n') { commitWmTextEdit(true); return true; }
    if (ch == L'\b' || ch < 0x20) return true;
    insertWmEditText(std::wstring(1, ch));
    wmBlinkBase_ = GetTickCount64();
    int wi = findWatermarkItem();
    if (wi >= 0 && !wmEditBuf_.empty()) {
        items_[wi].text = wmEditBuf_;
    }
    dirty_ = true;
    renderCanvas();
    if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) {
        InvalidateRect(subBarHwnd_, nullptr, FALSE);
    }
    return true;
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

bool PresenterSession::showingLaserProps() const {
    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    return showLaser_ && laserPropActive_ && !textEditing_ && !hasSel;
}

bool PresenterSession::shouldShowSubBar() const {
    if (showingLaserProps()) return true;
    if (clickThrough_) return false;
    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    return textEditing_ || hasSel || tool_ != Tool::None;
}

void PresenterSession::layoutSubBar() {
    subBtns_.clear();
    subSliderTrack_ = {};
    subSliderHit_ = {};
    if (!subBarHwnd_ || !barHwnd_) return;

    if (!shouldShowSubBar()) {
        ShowWindow(subBarHwnd_, SW_HIDE);
        if (outlineBarHwnd_) ShowWindow(outlineBarHwnd_, SW_HIDE);
        return;
    }

    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    const bool inLaser = showingLaserProps();
    const Tool effTool = hasSel ? items_[selectedItem_].tool : tool_;
    const bool inShape = !inLaser && (effTool == Tool::Rect || effTool == Tool::Ellipse ||
                                      effTool == Tool::Triangle || effTool == Tool::Line ||
                                      effTool == Tool::Arrow || effTool == Tool::Distance ||
                                      effTool == Tool::Angle);
    const bool inBrush = !inLaser && (effTool == Tool::Pen || effTool == Tool::Highlighter);
    const bool inMask  = !inLaser && (effTool == Tool::Mosaic || effTool == Tool::Blur || effTool == Tool::SmartErase);
    const bool inText  = !inLaser && (effTool == Tool::Text || textEditing_);
    const bool inWm    = !inLaser && !textEditing_ && !hasSel && tool_ == Tool::Watermark;
    const bool inSpot  = !inLaser && (!hasSel && !textEditing_ && tool_ == Tool::Spotlight);
    const bool needColor = inLaser || (!inMask && !inSpot);

    const int padX = px(10.0f);
    const int itemS = px(24.0f);
    const int gap = px(4.0f);
    const int groupGap = px(10.0f);
    const int iy = (subBarH_ - itemS) / 2;
    int x = padX;

    if (inLaser) {
        x += px(30.0f); // 左侧“激”标识
    } else if (inShape) {
        subBtns_.push_back(SubBtn{ SubBtnId::ToolRect,     RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolRect),     0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolEllipse,  RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolEllipse),  0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolTriangle, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolTriangle), 0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolLine,     RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolLine),     0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolArrow,    RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolArrow),    0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolDistance, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolDistance), 0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolAngle,    RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolAngle),    0 }); x += itemS;
    } else if (inBrush) {
        subBtns_.push_back(SubBtn{ SubBtnId::ToolPen,         RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolPen),         0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolHighlighter, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolHighlighter), 0 }); x += itemS;
    } else if (inMask) {
        subBtns_.push_back(SubBtn{ SubBtnId::ToolMosaic,     RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolMosaic),     0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolBlur,       RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolBlur),       0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::ToolSmartErase, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolSmartErase), 0 }); x += itemS + groupGap - px(2.0f);
        subBtns_.push_back(SubBtn{ SubBtnId::MaskBrush,      RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolMaskBrush),  0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::MaskRect,       RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolMaskRect),   0 }); x += itemS;
    } else if (!inLaser && effTool == Tool::Magnifier) {
        subBtns_.push_back(SubBtn{ SubBtnId::MagCircle, RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolMagCircle), 0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::MagRect,   RECT{ x, iy, x + itemS, iy + itemS }, tr(StrId::ToolMagRect),   0 }); x += itemS;
    } else if (inText) {
        const int fontBtnW = px(88.0f);
        subBtns_.push_back(SubBtn{ SubBtnId::TextFont,    RECT{ x, iy, x + fontBtnW, iy + itemS }, tr(StrId::ToolSelectFont),    0 }); x += fontBtnW + gap + px(2.0f);
        subBtns_.push_back(SubBtn{ SubBtnId::TextBold,    RECT{ x, iy, x + itemS, iy + itemS },    tr(StrId::ToolBold),          0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::TextItalic,  RECT{ x, iy, x + itemS, iy + itemS },    tr(StrId::ToolItalic),        0 }); x += itemS + gap;
        subBtns_.push_back(SubBtn{ SubBtnId::TextOutline, RECT{ x, iy, x + itemS, iy + itemS },    tr(StrId::ToolOutlineToggle), 0 }); x += itemS;
    } else if (inWm) {
        const int txtW = px(104.0f);
        const int fontBtnW = px(88.0f);
        subBtns_.push_back(SubBtn{ SubBtnId::WatermarkText, RECT{ x, iy, x + txtW, iy + itemS },     tr(StrId::WatermarkTextTip), 0 }); x += txtW + gap + px(2.0f);
        subBtns_.push_back(SubBtn{ SubBtnId::TextFont,      RECT{ x, iy, x + fontBtnW, iy + itemS }, tr(StrId::ToolSelectFont),   0 }); x += fontBtnW;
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
    ShowWindow(subBarHwnd_, SW_SHOWNOACTIVATE);
    layoutOutlineBar();
    repositionAttachedBars();
    InvalidateRect(subBarHwnd_, nullptr, FALSE);
}

void PresenterSession::layoutOutlineBar() {
    outlineBtns_.clear();
    outlineSliderTrack_ = {};
    outlineSliderHit_ = {};
    wmAngleTrack_ = {};
    wmAngleHit_ = {};
    wmOpacityTrack_ = {};
    wmOpacityHit_ = {};
    thirdBarIsDist_ = false;
    thirdBarIsAngle_ = false;
    thirdBarIsWm_ = false;
    if (!outlineBarHwnd_ || !subBarHwnd_) return;

    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    const bool selIsText = hasSel && items_[selectedItem_].tool == Tool::Text;
    const bool selIsDist = hasSel && items_[selectedItem_].tool == Tool::Distance;
    const bool selIsAngle = hasSel && items_[selectedItem_].tool == Tool::Angle;
    const bool showTextProps = !showingLaserProps() && (tool_ == Tool::Text || textEditing_ || selIsText);
    const bool curOutline = textEditing_ ? activeOutline_ : (selIsText ? items_[selectedItem_].outline : activeOutline_);
    const bool showOutline = !clickThrough_ && showTextProps && curOutline;
    const bool showDist = !clickThrough_ && !showingLaserProps() && !textEditing_ && !showOutline &&
                          (selIsDist || (!hasSel && tool_ == Tool::Distance));
    const bool showAngle = !clickThrough_ && !showingLaserProps() && !textEditing_ && !showOutline && !showDist &&
                           (selIsAngle || (!hasSel && tool_ == Tool::Angle));
    const bool showWm = !clickThrough_ && !showingLaserProps() && !textEditing_ && !showOutline && !showDist && !showAngle &&
                        (!hasSel && tool_ == Tool::Watermark);

    if (!showOutline && !showDist && !showAngle && !showWm) {
        ShowWindow(outlineBarHwnd_, SW_HIDE);
        return;
    }

    const int padX = px(10.0f);
    const int itemS = px(24.0f);
    const int gap = px(4.0f);
    const int iy = (outlineBarH_ - itemS) / 2;

    if (showDist) {
        thirdBarIsDist_ = true;
        int x = padX;
        const int valW = px(58.0f);
        outlineBtns_.push_back(SubBtn{ SubBtnId::DistCustom, RECT{ x, iy, x + valW, iy + itemS }, tr(StrId::DistCustomTip), 0 });
        x += valW + px(10.0f);

        const int uMmW = px(30.0f), uCmW = px(30.0f), uMW = px(24.0f), uKmW = px(30.0f), uMoreW = px(28.0f);
        const int uGap = px(2.0f);
        outlineBtns_.push_back(SubBtn{ SubBtnId::DistUnitMm,   RECT{ x, iy, x + uMmW,   iy + itemS }, L"mm", 0 }); x += uMmW + uGap;
        outlineBtns_.push_back(SubBtn{ SubBtnId::DistUnitCm,   RECT{ x, iy, x + uCmW,   iy + itemS }, L"cm", 0 }); x += uCmW + uGap;
        outlineBtns_.push_back(SubBtn{ SubBtnId::DistUnitM,    RECT{ x, iy, x + uMW,    iy + itemS }, L"m",  0 }); x += uMW  + uGap;
        outlineBtns_.push_back(SubBtn{ SubBtnId::DistUnitKm,   RECT{ x, iy, x + uKmW,   iy + itemS }, L"km", 0 }); x += uKmW + uGap;
        outlineBtns_.push_back(SubBtn{ SubBtnId::DistUnitMore, RECT{ x, iy, x + uMoreW, iy + itemS }, tr(StrId::DistMoreUnits), 0 });
        x += uMoreW + px(10.0f);

        const int decW = px(78.0f);
        outlineBtns_.push_back(SubBtn{ SubBtnId::DistDecimals, RECT{ x, iy, x + decW, iy + itemS }, tr(StrId::DistDecTip), 0 });
        x += decW + padX;

        outlineBarW_ = x;
        ShowWindow(outlineBarHwnd_, SW_SHOWNOACTIVATE);
        InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
        return;
    }

    if (showAngle) {
        thirdBarIsAngle_ = true;
        int x = padX;
        const int uGap = px(2.0f);
        const int rW = px(42.0f);
        outlineBtns_.push_back(SubBtn{ SubBtnId::Angle360, RECT{ x, iy, x + rW, iy + itemS }, tr(StrId::AngleRange360), 0 }); x += rW + uGap;
        outlineBtns_.push_back(SubBtn{ SubBtnId::Angle180, RECT{ x, iy, x + rW, iy + itemS }, tr(StrId::AngleRange180), 0 }); x += rW + px(10.0f);

        const int degW = px(30.0f), radW = px(36.0f);
        outlineBtns_.push_back(SubBtn{ SubBtnId::AngleDeg, RECT{ x, iy, x + degW, iy + itemS }, tr(StrId::AngleUnitDeg), 0 }); x += degW + uGap;
        outlineBtns_.push_back(SubBtn{ SubBtnId::AngleRad, RECT{ x, iy, x + radW, iy + itemS }, tr(StrId::AngleUnitRad), 0 }); x += radW + px(10.0f);

        const int decW = px(78.0f);
        outlineBtns_.push_back(SubBtn{ SubBtnId::AngleDecimals, RECT{ x, iy, x + decW, iy + itemS }, tr(StrId::DistDecTip), 0 });
        x += decW + padX;

        outlineBarW_ = x;
        ShowWindow(outlineBarHwnd_, SW_SHOWNOACTIVATE);
        InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
        return;
    }

    if (showWm) {
        thirdBarIsWm_ = true;
        const int midY = outlineBarH_ / 2;
        const int halfH = std::max(2, px(2.2f));
        const int sliderW = px(92.0f);
        const int lblW = px(34.0f);
        const int valW = px(38.0f);
        int x = padX + lblW;
        wmAngleTrack_ = RECT{ x, midY - halfH, x + sliderW, midY + halfH };
        wmAngleHit_   = RECT{ x - px(8.0f), 0, x + sliderW + px(8.0f), outlineBarH_ };
        x += sliderW + px(6.0f) + valW + px(6.0f) + lblW;

        wmOpacityTrack_ = RECT{ x, midY - halfH, x + sliderW, midY + halfH };
        wmOpacityHit_   = RECT{ x - px(8.0f), 0, x + sliderW + px(8.0f), outlineBarH_ };
        x += sliderW + px(6.0f) + valW + px(6.0f);

        const int clrW = px(68.0f);
        outlineBtns_.push_back(SubBtn{ SubBtnId::WatermarkClear, RECT{ x, iy, x + clrW, iy + itemS }, tr(StrId::WatermarkClear), 0 });
        x += clrW + padX;

        outlineBarW_ = x;
        ShowWindow(outlineBarHwnd_, SW_SHOWNOACTIVATE);
        InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
        return;
    }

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
    ShowWindow(outlineBarHwnd_, SW_SHOWNOACTIVATE);
    InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
}

void PresenterSession::repositionAttachedBars() {
    if (!barHwnd_ || !subBarHwnd_) return;
    RECT barRc{};
    GetWindowRect(barHwnd_, &barRc);
    HMONITOR mon = MonitorFromRect(&barRc, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    RECT monRc = (mon && GetMonitorInfoW(mon, &mi)) ? mi.rcWork : primaryMon_;

    const bool showOutline = (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_) && outlineBarW_ > 0);
    const int gap = px(6.0f);
    const int neededAbove = subBarH_ + gap + (showOutline ? (outlineBarH_ + gap) : 0);
    const bool placeBelow = (barRc.top - neededAbove < monRc.top + 8) &&
                            (barRc.bottom + neededAbove <= monRc.bottom - 4);
    subBarsBelow_ = placeBelow;

    int sx = (barRc.left + barRc.right - subBarW_) / 2;
    sx = std::clamp<int>(sx, monRc.left + 8, std::max<int>(monRc.left + 8, monRc.right - subBarW_ - 8));
    int sy = placeBelow ? (barRc.bottom + gap) : (barRc.top - subBarH_ - gap);
    SetWindowPos(subBarHwnd_, HWND_TOPMOST, sx, sy, subBarW_, subBarH_, SWP_NOACTIVATE);

    if (showOutline) {
        int ox = sx + (subBarW_ - outlineBarW_) / 2;
        ox = std::clamp<int>(ox, monRc.left + 8, std::max<int>(monRc.left + 8, monRc.right - outlineBarW_ - 8));
        int oy = placeBelow ? (sy + subBarH_ + gap) : (sy - outlineBarH_ - gap);
        SetWindowPos(outlineBarHwnd_, HWND_TOPMOST, ox, oy, outlineBarW_, outlineBarH_, SWP_NOACTIVATE);
    }
}

bool PresenterSession::isPointOnBars(POINT screenPt) const {
    auto inHwnd = [&](HWND h) {
        if (!h || !IsWindowVisible(h)) return false;
        RECT rc{};
        return GetWindowRect(h, &rc) && PtInRect(&rc, screenPt);
    };
    return inHwnd(barHwnd_) || inHwnd(subBarHwnd_) || inHwnd(outlineBarHwnd_);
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

    if (showingLaserProps()) {
        laserWidth_ = std::round(2.0f + t * (16.0f - 2.0f));
        if (!laserStrokes_.empty()) laserStrokes_.back().width = laserWidth_;
    } else if (!hasSel && !textEditing_ && tool_ == Tool::Watermark) {
        activeWmFontSize_ = std::round(kMinFontSize + t * (kMaxFontSize - kMinFontSize));
        bool needUndo = !sliderUndoPushed_;
        if (needUndo) sliderUndoPushed_ = true;
        syncWatermarkToItems(needUndo);
    } else if (!hasSel && !textEditing_ && tool_ == Tool::Spotlight) {
        spotlightRadius_ = std::round(70.0f + t * (380.0f - 70.0f));
    } else if (isZoom) {
        float z = std::clamp(std::round((kMinZoom + t * (kMaxZoom - kMinZoom)) * 10.0f) * 0.1f, kMinZoom, kMaxZoom);
        if (!hasSel) activeZoom_ = z;
        if (selIsMag) {
            if (!sliderUndoPushed_) { pushUndo(); sliderUndoPushed_ = true; }
            items_[selectedItem_].zoom = z;
        }
    } else if (isFont) {
        float fs = std::round(kMinFontSize + t * (kMaxFontSize - kMinFontSize));
        if (!hasSel) activeFontSize_ = fs;
        if (selIsText) {
            if (!sliderUndoPushed_) { pushUndo(); sliderUndoPushed_ = true; }
            items_[selectedItem_].fontSize = fs;
        }
        if (textEditing_) updateImePos();
    } else {
        const Tool effTool = hasSel ? items_[selectedItem_].tool : tool_;
        const bool maskSlider = (effTool == Tool::Mosaic || effTool == Tool::Blur || effTool == Tool::SmartErase);
        const float maxSw = maskSlider ? kMaxMaskStrength : 40.0f;
        float sw = std::round(1.0f + t * (maxSw - 1.0f));
        if (!hasSel) strokeWFor(tool_) = sw;
        if (hasSel) {
            if (!sliderUndoPushed_) { pushUndo(); sliderUndoPushed_ = true; }
            auto& it = items_[selectedItem_];
            if (it.tool == Tool::Mosaic || it.tool == Tool::Blur) {
                it.maskStrength = sw;
                const ULONGLONG nowMs = GetTickCount64();
                if (nowMs - lastDragRenderMs_ >= 12) {
                    lastDragRenderMs_ = nowMs;
                    ensureDesktopSnap(false);
                    buildMaskPatch(it);
                } else {
                    if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
                    return;
                }
            } else {
                it.width = sw;
            }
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
        if (it.tool == Tool::Watermark) {
            if (!it.text.empty()) {
                AnnotationDocument::drawWatermarkTiled(
                    rt, D2D1::RectF(0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H)),
                    it.text, it.fontFamily, it.fontSize * dpi_,
                    it.colorRgb, it.watermarkAngle, it.watermarkOpacity);
            }
            return;
        }
        const float sw = it.width * dpi_;
        auto normR = D2D1::RectF(std::min(it.start.x, it.end.x), std::min(it.start.y, it.end.y),
                                 std::max(it.start.x, it.end.x), std::max(it.start.y, it.end.y));
        if (it.tool == Tool::SmartErase) {
            if (hasImage(it.maskImg)) {
                const auto& mImg = *it.maskImg;
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
                ComPtr<ID2D1Bitmap> bmp;
                if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(mImg.width, mImg.height),
                                               mImg.pixels.data(), static_cast<UINT32>(mImg.stride()),
                                               bp, &bmp))) {
                    D2D1_RECT_F dst = D2D1::RectF(
                        it.maskOrigin.x,
                        it.maskOrigin.y,
                        it.maskOrigin.x + static_cast<float>(mImg.width) * it.maskScaleX,
                        it.maskOrigin.y + static_cast<float>(mImg.height) * it.maskScaleY);
                    rt->DrawBitmap(bmp.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                }
            } else if (isDraft) {
                // 拖拽/涂抹过程中的青蓝半透明预览，松手瞬间执行内容识别填充
                ComPtr<ID2D1SolidColorBrush> fillBr, rimBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.28f), &fillBr)) &&
                    SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.92f), &rimBr))) {
                    if (!it.pts.empty()) {
                        const float brushDiam = maskBrushDiameter(it.width) * dpi_;
                        if (it.pts.size() == 1) {
                            float r = brushDiam * 0.5f;
                            rt->FillEllipse(D2D1::Ellipse(it.pts[0], r, r), fillBr.Get());
                        } else {
                            ComPtr<ID2D1PathGeometry> geo;
                            ComPtr<ID2D1GeometrySink> sink;
                            if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
                                sink->BeginFigure(it.pts[0], D2D1_FIGURE_BEGIN_HOLLOW);
                                for (size_t k = 1; k < it.pts.size(); ++k) sink->AddLine(it.pts[k]);
                                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                                sink->Close();
                                rt->DrawGeometry(geo.Get(), fillBr.Get(), brushDiam, roundStyle);
                            }
                        }
                    } else {
                        rt->FillRectangle(normR, fillBr.Get());
                        rt->DrawRectangle(normR, rimBr.Get(), 1.5f * dpi_, dashStyle);
                    }
                }
            }
            return;
        }
        if (it.tool == Tool::Mosaic || it.tool == Tool::Blur) {
            if (hasImage(it.maskImg)) {
                const auto& mImg = *it.maskImg;
                const D2D1_BITMAP_INTERPOLATION_MODE interpMode = (it.tool == Tool::Mosaic)
                    ? D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                    : D2D1_BITMAP_INTERPOLATION_MODE_LINEAR;
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
                ComPtr<ID2D1Bitmap> bmp;
                if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(mImg.width, mImg.height),
                                               mImg.pixels.data(), static_cast<UINT32>(mImg.stride()),
                                               bp, &bmp))) {
                    if (!it.pts.empty()) {
                        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
                            D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, interpMode);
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
                    } else if (it.tool == Tool::Mosaic && it.maskScaleX > 1.0f) {
                        const D2D1_RECT_F gridDst = D2D1::RectF(
                            it.maskOrigin.x,
                            it.maskOrigin.y,
                            it.maskOrigin.x + static_cast<float>(mImg.width) * it.maskScaleX,
                            it.maskOrigin.y + static_cast<float>(mImg.height) * it.maskScaleY);
                        rt->PushAxisAlignedClip(normR, D2D1_ANTIALIAS_MODE_ALIASED);
                        rt->DrawBitmap(bmp.Get(), gridDst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
                        rt->PopAxisAlignedClip();
                    } else {
                        rt->DrawBitmap(bmp.Get(), normR, 1.0f, interpMode);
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
            float z = std::clamp(it.zoom, kMinZoom, kMaxZoom);
            ComPtr<ID2D1SolidColorBrush> shBr, bgBr, whiteBr, rimBr;
            if (it.magnifierRect) {
                float cx = (normR.left + normR.right) * 0.5f;
                float cy = (normR.top + normR.bottom) * 0.5f;
                float hw = std::max(16.0f * dpi_, (normR.right - normR.left) * 0.5f);
                float hh = std::max(14.0f * dpi_, (normR.bottom - normR.top) * 0.5f);
                D2D1_RECT_F dstRc = D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh);
                float corner = std::min(6.0f * dpi_, std::min(hw, hh) * 0.35f);

                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f), &shBr))) {
                    D2D1_RECT_F shRc = D2D1::RectF(dstRc.left - 1.5f * dpi_, dstRc.top + 1.5f * dpi_,
                                                   dstRc.right + 1.5f * dpi_, dstRc.bottom + 4.5f * dpi_);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(shRc, corner + 1.5f * dpi_, corner + 1.5f * dpi_), shBr.Get());
                }
                if (board_ == BoardMode::Transparent && desktopSnapBrush_) {
                    desktopSnapBrush_->SetTransform(D2D1::Matrix3x2F::Scale(z, z, D2D1::Point2F(cx, cy)));
                    rt->FillRoundedRectangle(D2D1::RoundedRect(dstRc, corner, corner), desktopSnapBrush_.Get());
                } else {
                    D2D1_COLOR_F baseFill = (board_ == BoardMode::Black) ? D2D1::ColorF(0x0F172A, 1.0f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f);
                    if (SUCCEEDED(rt->CreateSolidColorBrush(baseFill, &bgBr))) {
                        rt->FillRoundedRectangle(D2D1::RoundedRect(dstRc, corner, corner), bgBr.Get());
                    }
                }
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), &whiteBr))) {
                    D2D1_RECT_F inRc = D2D1::RectF(dstRc.left + 1.5f * dpi_, dstRc.top + 1.5f * dpi_,
                                                   dstRc.right - 1.5f * dpi_, dstRc.bottom - 1.5f * dpi_);
                    float inC = std::max(1.0f, corner - 1.0f * dpi_);
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(inRc, inC, inC), whiteBr.Get(), 1.6f * dpi_);
                }
                if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(it.colorRgb, 1.0f), &rimBr))) {
                    rt->DrawRoundedRectangle(D2D1::RoundedRect(dstRc, corner, corner), rimBr.Get(), 2.8f * dpi_);
                }
                return;
            }

            float cx = (it.start.x + it.end.x) * 0.5f;
            float cy = (it.start.y + it.end.y) * 0.5f;
            float r = std::max(18.0f * dpi_, std::max(std::abs(it.end.x - it.start.x), std::abs(it.end.y - it.start.y)) * 0.5f);

            // 直接复用缓存整屏 BitmapBrush 做单次 FillEllipse 缩放填充（GPU 显存采样，零离屏层分配）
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

        const float alpha = (it.tool == Tool::Highlighter) ? 0.36f : 0.96f;
        auto makeItemBrush = [&]() -> ComPtr<ID2D1SolidColorBrush> {
            ComPtr<ID2D1SolidColorBrush> b;
            rt->CreateSolidColorBrush(colorFromRGB(it.colorRgb, alpha), &b);
            return b;
        };

        if (it.tool == Tool::Rect) {
            ScopedRotation xf(rt, it.textAngle, rectCenterF(normR));
            AnnotationDocument::drawRoundedRectShape(rt, normR, it.cornerRadii, it.colorRgb, sw);
        } else if (it.tool == Tool::Ellipse) {
            if (auto br = makeItemBrush()) {
                ScopedRotation xf(rt, it.textAngle, rectCenterF(normR));
                D2D1_ELLIPSE el = D2D1::Ellipse(
                    D2D1::Point2F((normR.left + normR.right) * 0.5f, (normR.top + normR.bottom) * 0.5f),
                    (normR.right - normR.left) * 0.5f, (normR.bottom - normR.top) * 0.5f);
                rt->DrawEllipse(el, br.Get(), sw);
            }
        } else if (it.tool == Tool::Triangle) {
            AnnotationDocument::drawPolygonShape(rt, triangleVertices(it.start, it.end, it.pts),
                                                it.colorRgb, sw);
        } else if (it.tool == Tool::Distance) {
            AnnotationDocument::drawDistanceMeasure(rt, it.start, it.end, it.colorRgb, sw,
                                                    it.distUnit, it.distDecimals, it.distHasCustom, it.distCustomValue, dpi_);
        } else if (it.tool == Tool::Angle) {
            AnnotationDocument::drawAngleMeasure(rt, it.start, it.end, it.angleEnd, true,
                                                 it.colorRgb, sw, it.angleRange, it.angleUnit, it.angleDecimals,
                                                 dpi_, it.angleArcR);
        } else if (it.tool == Tool::Line) {
            const auto anchors = lineAnchorPoints(it.start, it.end, it.pts);
            AnnotationDocument::drawLinePath(rt, anchors, it.arrowKind == ArrowKind::Curved,
                                             it.colorRgb, it.width, dpi_);
        } else if (it.tool == Tool::Arrow) {
            AnnotationDocument::drawArrow(rt, it.start, it.end, it.arrowMid, it.colorRgb,
                                          it.width, dpi_, it.arrowKind, it.arrowTapered);
        } else if (it.tool == Tool::Pen || it.tool == Tool::Highlighter) {
            if (it.pts.size() < 2) return;
            auto br = makeItemBrush();
            if (!br) return;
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
            float r = std::clamp((11.0f + it.width * 1.15f) * dpi_, 12.0f * dpi_, 57.0f * dpi_);
            ComPtr<ID2D1SolidColorBrush> br = makeItemBrush();
            ComPtr<ID2D1SolidColorBrush> whiteBr;
            if (br && SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                rt->FillEllipse(D2D1::Ellipse(it.start, r, r), br.Get());
                rt->DrawEllipse(D2D1::Ellipse(it.start, r, r), whiteBr.Get(), 2.0f * dpi_);
                std::wstring num = std::to_wstring(it.stepNumber);
                ComPtr<IDWriteTextFormat> sfmt = textFormatFor(L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD,
                                                               DWRITE_FONT_STYLE_NORMAL, r * 1.05f, L"en-US",
                                                               DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (sfmt) {
                    rt->DrawTextW(num.c_str(), static_cast<UINT32>(num.size()), sfmt.Get(),
                                  D2D1::RectF(it.start.x - r, it.start.y - r, it.start.x + r, it.start.y + r),
                                  whiteBr.Get());
                }
            }
        } else if (it.tool == Tool::Text) {
            if (it.text.empty()) return;
            if (auto layout = AnnotationDocument::createTextLayout(it.text, it.fontSize * dpi_, it.bold, it.italic, it.fontFamily)) {
                if (it.textAngle != 0.0f) {
                    auto sz = textSizeOf(it);
                    D2D1_POINT_2F c = D2D1::Point2F(it.start.x + sz.width * 0.5f,
                                                    it.start.y + sz.height * 0.5f);
                    D2D1_MATRIX_3X2_F oldXf{};
                    rt->GetTransform(&oldXf);
                    rt->SetTransform(D2D1::Matrix3x2F::Rotation(it.textAngle, c) * oldXf);
                    AnnotationDocument::drawStyledText(rt, layout.Get(), it.start,
                                                       it.colorRgb, it.outline, it.outlineColorRgb, it.outlineWidth * dpi_);
                    rt->SetTransform(oldXf);
                } else {
                    AnnotationDocument::drawStyledText(rt, layout.Get(), it.start,
                                                       it.colorRgb, it.outline, it.outlineColorRgb, it.outlineWidth * dpi_);
                }
            }
        }
    };

    for (size_t i = 0; i < items_.size(); ++i) {
        if (textEditing_ && static_cast<int>(i) == textEditIdx_) continue;
        if (distEditing_ && static_cast<int>(i) == distEditIdx_ && items_[i].tool == Tool::Distance) {
            const auto& it = items_[i];
            const float sw = it.width * dpi_;
            AnnotationDocument::DistanceInlineEditDraw ed;
            const bool showBuf = (!distEditInBar_ || !distEditBuf_.empty());
            if (showBuf) {
                ed.editBuf = &distEditBuf_;
                ed.anchorPos = distEditInBar_ ? distEditCaret_ : distEditAnchor_;
                ed.caretPos = distEditCaret_;
                ed.showFrame = !distEditInBar_;
                ed.caretVisible = !distEditInBar_ && (((now - distBlinkBase_) / 530) % 2 == 0);
            }
            AnnotationDocument::drawDistanceMeasure(
                rt, it.start, it.end, it.colorRgb, sw,
                it.distUnit, it.distDecimals,
                showBuf ? true : false, it.distCustomValue, dpi_,
                showBuf ? &ed : nullptr);
            continue;
        }
        drawOneItem(items_[i], false);
    }
    if ((drawing_ || angleWaitingSecondArm_) && draftItem_.tool != Tool::Spotlight &&
        draftItem_.tool != Tool::Step && draftItem_.tool != Tool::Text &&
        draftItem_.tool != Tool::Watermark) {
        if (draftItem_.tool == Tool::Angle) {
            AnnotationDocument::drawAngleMeasure(
                rt, draftItem_.start, draftItem_.end, draftItem_.angleEnd,
                angleWaitingSecondArm_, draftItem_.colorRgb, draftItem_.width * dpi_,
                draftItem_.angleRange, draftItem_.angleUnit, draftItem_.angleDecimals, dpi_);
        } else {
            drawOneItem(draftItem_, true);
        }
    }

    // 选中态虚线高亮框 + 文字右下角缩放圆点手柄 + 顶部旋转手柄 + 角度 3 端点微调手柄（与截图模式 100% 一致）
    if (!textEditing_ && !(distEditing_ && !distEditInBar_) && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
        const auto& sel = items_[selectedItem_];
        D2D1_RECT_F b = boundsOfItem(sel);
        float pad = 4.0f * dpi_;
        b.left -= pad; b.top -= pad; b.right += pad; b.bottom += pad;
        ComPtr<ID2D1SolidColorBrush> selBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.95f), &selBr))) {
            if (sel.tool == Tool::Rect || sel.tool == Tool::Ellipse) {
                // 矩形 / 椭圆：虚线框、右下缩放圆点、顶部旋转手柄随整体旋转；方形另有四角内部圆角柄
                const D2D1_RECT_F localRc = makeNormRectF(sel.start, sel.end);
                const D2D1_RECT_F lr = expandRectF(localRc, 4.0f * dpi_);
                ScopedRotation xf(rt, sel.textAngle, rectCenterF(lr));
                rt->DrawRectangle(lr, selBr.Get(), 1.5f * dpi_, dashStyle);
                ComPtr<ID2D1SolidColorBrush> whiteBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                    D2D1_ELLIPSE szHdl = D2D1::Ellipse(D2D1::Point2F(lr.right, lr.bottom), 5.0f * dpi_, 5.0f * dpi_);
                    rt->FillEllipse(szHdl, whiteBr.Get());
                    rt->DrawEllipse(szHdl, selBr.Get(), 1.8f * dpi_);
                    D2D1_POINT_2F rotHdl = D2D1::Point2F((lr.left + lr.right) * 0.5f, lr.top - 18.0f * dpi_);
                    rt->DrawLine(D2D1::Point2F((lr.left + lr.right) * 0.5f, lr.top), rotHdl, selBr.Get(), 1.5f * dpi_);
                    D2D1_ELLIPSE rh = D2D1::Ellipse(rotHdl, 5.0f * dpi_, 5.0f * dpi_);
                    rt->FillEllipse(rh, whiteBr.Get());
                    rt->DrawEllipse(rh, selBr.Get(), 1.8f * dpi_);
                    if (sel.tool == Tool::Rect) {
                        // 在旋转变换内部用「未旋转的局部位置」绘制，transform 自动把它们转到世界坐标
                        for (const auto& hp : cornerHandlePositions(localRc, 24.0f * dpi_, sel.cornerRadii, 0.0f)) {
                            D2D1_ELLIPSE hdl = D2D1::Ellipse(hp, 5.0f * dpi_, 5.0f * dpi_);
                            rt->FillEllipse(hdl, whiteBr.Get());
                            rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                        }
                    }
                }
            } else if (sel.tool == Tool::Angle) {
                // 蓝色虚线选中框 + 三个端点 + 弧中点半径拖柄 + 右下角整体缩放圆点
                rt->DrawRectangle(b, selBr.Get(), 1.5f * dpi_, dashStyle);
                const D2D1_POINT_2F arcH = angleArcHandlePos(sel.start, sel.end, sel.angleEnd,
                                                               sel.angleRange, dpi_, sel.angleArcR);
                ComPtr<ID2D1SolidColorBrush> whiteBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                    for (D2D1_POINT_2F hp : { sel.start, sel.end, sel.angleEnd, arcH }) {
                        D2D1_ELLIPSE hdl = D2D1::Ellipse(hp, 5.0f * dpi_, 5.0f * dpi_);
                        rt->FillEllipse(hdl, whiteBr.Get());
                        rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                    }
                    // 右下角整体缩放圆点（与截图侧同款白底蓝边）：上一轮 Angle 专属分支漏画，补上才可拖
                    D2D1_ELLIPSE hdl = D2D1::Ellipse(D2D1::Point2F(b.right, b.bottom), 5.0f * dpi_, 5.0f * dpi_);
                    rt->FillEllipse(hdl, whiteBr.Get());
                    rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                }
            } else if (sel.tool == Tool::Line) {
                // 直线选中态：所有锚点空心圆 + 每段中点实心蓝拖出柄（拖出柄可无限新增锚点）
                const auto anchors = lineAnchorPoints(sel.start, sel.end, sel.pts);
                ComPtr<ID2D1SolidColorBrush> whiteBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                    for (const auto& hp : anchors) {
                        D2D1_ELLIPSE hdl = D2D1::Ellipse(hp, 5.0f * dpi_, 5.0f * dpi_);
                        rt->FillEllipse(hdl, whiteBr.Get());
                        rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                    }
                }
                for (const auto& hp : lineMidHandles(anchors, sel.arrowKind == ArrowKind::Curved))
                    rt->FillEllipse(D2D1::Ellipse(hp, 4.0f * dpi_, 4.0f * dpi_), selBr.Get());
            } else if (sel.tool == Tool::Arrow) {
                // 箭头选中态：头尾端点空心圆、中间点实心小点（仅选中时显示）
                const D2D1_POINT_2F middle = arrowMidPoint(sel.start, sel.end, sel.arrowMid, sel.arrowKind);
                ComPtr<ID2D1SolidColorBrush> whiteBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                    for (D2D1_POINT_2F hp : { sel.start, sel.end }) {
                        D2D1_ELLIPSE hdl = D2D1::Ellipse(hp, 5.0f * dpi_, 5.0f * dpi_);
                        rt->FillEllipse(hdl, whiteBr.Get());
                        rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                    }
                }
                rt->FillEllipse(D2D1::Ellipse(middle, 4.0f * dpi_, 4.0f * dpi_), selBr.Get());
            } else if (sel.tool == Tool::Text) {
                // 文字标注：选中虚线框、右下缩放圆点、顶部旋转手柄全部随文字一起旋转
                auto sz = textSizeOf(sel);
                D2D1_RECT_F lr = D2D1::RectF(sel.start.x - pad, sel.start.y - pad,
                                             sel.start.x + sz.width + pad, sel.start.y + sz.height + pad);
                D2D1_POINT_2F c{ (lr.left + lr.right) * 0.5f, (lr.top + lr.bottom) * 0.5f };
                D2D1_MATRIX_3X2_F oldXf{};
                rt->GetTransform(&oldXf);
                if (sel.textAngle != 0.0f)
                    rt->SetTransform(D2D1::Matrix3x2F::Rotation(sel.textAngle, c) * oldXf);
                rt->DrawRectangle(lr, selBr.Get(), 1.5f * dpi_, dashStyle);
                ComPtr<ID2D1SolidColorBrush> whiteBr;
                if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                    D2D1_ELLIPSE szHdl = D2D1::Ellipse(D2D1::Point2F(lr.right, lr.bottom), 5.0f * dpi_, 5.0f * dpi_);
                    rt->FillEllipse(szHdl, whiteBr.Get());
                    rt->DrawEllipse(szHdl, selBr.Get(), 1.8f * dpi_);
                    D2D1_POINT_2F rotHdl = D2D1::Point2F((lr.left + lr.right) * 0.5f, lr.top - 18.0f * dpi_);
                    rt->DrawLine(D2D1::Point2F((lr.left + lr.right) * 0.5f, lr.top), rotHdl, selBr.Get(), 1.5f * dpi_);
                    D2D1_ELLIPSE rh = D2D1::Ellipse(rotHdl, 5.0f * dpi_, 5.0f * dpi_);
                    rt->FillEllipse(rh, whiteBr.Get());
                    rt->DrawEllipse(rh, selBr.Get(), 1.8f * dpi_);
                }
                if (sel.textAngle != 0.0f) rt->SetTransform(oldXf);
            } else {
                // 测量工具选中后不要蓝色虚线框，只保留两个端点手柄（老大明确要求）
                if (sel.tool != Tool::Distance)
                    rt->DrawRectangle(b, selBr.Get(), 1.5f * dpi_, dashStyle);
                // 测量：起终点两个端点手柄（明确无中间点、无整体缩放圆点）
                if (sel.tool == Tool::Distance) {
                    ComPtr<ID2D1SolidColorBrush> whiteBr;
                    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                        for (D2D1_POINT_2F hp : { sel.start, sel.end }) {
                            D2D1_ELLIPSE hdl = D2D1::Ellipse(hp, 5.0f * dpi_, 5.0f * dpi_);
                            rt->FillEllipse(hdl, whiteBr.Get());
                            rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                        }
                    }
                }
                // 三角形：所有顶点空心圆 + 每段中点实心蓝拖出柄（可无限细分出多角形）
                if (sel.tool == Tool::Triangle) {
                    const auto v = triangleVertices(sel.start, sel.end, sel.pts);
                    ComPtr<ID2D1SolidColorBrush> whiteBr;
                    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr))) {
                        for (const auto& hp : v) {
                            D2D1_ELLIPSE hdl = D2D1::Ellipse(hp, 5.0f * dpi_, 5.0f * dpi_);
                            rt->FillEllipse(hdl, whiteBr.Get());
                            rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                        }
                    }
                    for (const auto& hp : polygonMidHandles(v))
                        rt->FillEllipse(D2D1::Ellipse(hp, 4.0f * dpi_, 4.0f * dpi_), selBr.Get());
                }
                // 右下角整体缩放圆点（序号/放大镜/遮挡/画笔）：与截图侧、文字同款白底蓝边
                if (hasCornerResizeOrdinal(static_cast<int>(sel.tool))) {
                    ComPtr<ID2D1SolidColorBrush> whiteBr;
                    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &whiteBr)) && whiteBr) {
                        D2D1_ELLIPSE hdl = D2D1::Ellipse(D2D1::Point2F(b.right, b.bottom), 5.0f * dpi_, 5.0f * dpi_);
                        rt->FillEllipse(hdl, whiteBr.Get());
                        rt->DrawEllipse(hdl, selBr.Get(), 1.8f * dpi_);
                    }
                }
            }
        }
    }

    // 正在编辑的多行文字（与截图模式完全一致：纯净柔和蓝色虚线框、无灰底遮挡 + 选区高亮 + 闪烁光标 + 右下角缩放手柄）
    if (textEditing_) {
        // 编辑框 / 文字 / 选区高亮 / 光标 / 右下缩放手柄整体跟随文字旋转（离开作用域自动恢复 transform）
        ScopedRotation xf(rt, textEditAngle_, rectCenterF(activeTextLocalRect()));
        const float fs = activeFontSize_ * dpi_;
        D2D1_RECT_F tb{}, box{};
        measureActiveTextBounds(tb, box);
        ComPtr<ID2D1SolidColorBrush> boxBd, selBg, caretBr, whiteBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.90f), &boxBd)) &&
            SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.38f), &selBg)) &&
            SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(colorFor(Tool::Text), 1.0f), &caretBr)) &&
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
                                                       colorFor(Tool::Text), activeOutline_, activeOutlineColor_, activeOutlineWidth_ * dpi_);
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

    // 马赛克/模糊/智能橡皮擦涂抹模式：在画布光标处绘制圆形笔刷大小预览圈
    if (!clickThrough_ && !textEditing_ &&
        (tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) && maskBrushMode_) {
        float r = maskBrushDiameter(strokeWFor(tool_)) * dpi_ * 0.5f;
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

    // 流线型锥形激光笔尾迹（参考 Snow Shot：平滑曲线 + 尾部针尖渐粗至圆润笔头，多笔独立互不粘连）
    if (!laserStrokes_.empty()) {
        constexpr float kLaserLife = 720.0f;

        auto drawTaperedRibbon = [&](const std::vector<D2D1_POINT_2F>& pts,
                                     const std::vector<float>& radii,
                                     ID2D1SolidColorBrush* br,
                                     float radiusScale) {
            const size_t n = pts.size();
            if (n < 2) return;
            std::vector<D2D1_POINT_2F> leftPts(n), rightPts(n);
            D2D1_POINT_2F prevDir{ 1.0f, 0.0f };
            for (size_t k = 0; k < n; ++k) {
                D2D1_POINT_2F d{ 0.0f, 0.0f };
                if (k == 0) {
                    d.x = pts[1].x - pts[0].x;
                    d.y = pts[1].y - pts[0].y;
                } else if (k + 1 == n) {
                    d.x = pts[n - 1].x - pts[n - 2].x;
                    d.y = pts[n - 1].y - pts[n - 2].y;
                } else {
                    float dx1 = pts[k].x - pts[k - 1].x, dy1 = pts[k].y - pts[k - 1].y;
                    float l1 = std::hypot(dx1, dy1);
                    float dx2 = pts[k + 1].x - pts[k].x, dy2 = pts[k + 1].y - pts[k].y;
                    float l2 = std::hypot(dx2, dy2);
                    if (l1 > 1e-3f) { d.x += dx1 / l1; d.y += dy1 / l1; }
                    if (l2 > 1e-3f) { d.x += dx2 / l2; d.y += dy2 / l2; }
                }
                float dl = std::hypot(d.x, d.y);
                if (dl > 1e-3f) {
                    d.x /= dl; d.y /= dl;
                    prevDir = d;
                } else {
                    d = prevDir;
                }
                float nx = -d.y, ny = d.x;
                float r = radii[k] * radiusScale;
                leftPts[k]  = D2D1::Point2F(pts[k].x + nx * r, pts[k].y + ny * r);
                rightPts[k] = D2D1::Point2F(pts[k].x - nx * r, pts[k].y - ny * r);
            }

            ComPtr<ID2D1PathGeometry> geo;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
                sink->BeginFigure(leftPts[0], D2D1_FIGURE_BEGIN_FILLED);
                for (size_t k = 1; k < n; ++k) sink->AddLine(leftPts[k]);
                for (size_t k = n; k > 0; --k) sink->AddLine(rightPts[k - 1]);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(geo.Get(), br);
            }
            // 笔头饱满圆帽 + 急折角圆滑补齐（消除急转弯缝隙）
            float tipR = radii.back() * radiusScale;
            if (tipR > 0.35f) {
                rt->FillEllipse(D2D1::Ellipse(pts.back(), tipR, tipR), br);
            }
            for (size_t k = 1; k + 1 < n; ++k) {
                float r = radii[k] * radiusScale;
                if (r < 0.8f) continue;
                float dx1 = pts[k].x - pts[k - 1].x, dy1 = pts[k].y - pts[k - 1].y;
                float dx2 = pts[k + 1].x - pts[k].x, dy2 = pts[k + 1].y - pts[k].y;
                float l1 = std::hypot(dx1, dy1), l2 = std::hypot(dx2, dy2);
                if (l1 > 1e-3f && l2 > 1e-3f) {
                    float dot = (dx1 * dx2 + dy1 * dy2) / (l1 * l2);
                    if (dot < 0.80f) {
                        rt->FillEllipse(D2D1::Ellipse(pts[k], r, r), br);
                    }
                }
            }
        };

        for (const auto& stroke : laserStrokes_) {
            struct SamplePt { D2D1_POINT_2F pt; float age; };
            std::vector<SamplePt> alive;
            alive.reserve(stroke.pts.size());
            for (const auto& p : stroke.pts) {
                float age = static_cast<float>(now - p.tickMs);
                if (age < kLaserLife) {
                    alive.push_back(SamplePt{ p.pt, age });
                }
            }
            if (alive.empty()) continue;

            const float headR = std::max(1.5f * dpi_, stroke.width * 0.58f * dpi_);
            const float tipLife = std::clamp(1.0f - alive.back().age / kLaserLife, 0.0f, 1.0f);
            const float tipFade = std::clamp(tipLife * 1.45f, 0.0f, 1.0f);

            ComPtr<ID2D1SolidColorBrush> mainBr, haloBr;
            if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(stroke.colorRgb, 0.96f * tipFade), &mainBr)) ||
                FAILED(rt->CreateSolidColorBrush(colorFromRGB(stroke.colorRgb, 0.12f * tipFade), &haloBr))) {
                continue;
            }

            if (alive.size() == 1) {
                float r = headR * std::sqrt(tipLife);
                if (r > 0.35f) {
                    rt->FillEllipse(D2D1::Ellipse(alive[0].pt, r * 1.28f, r * 1.28f), haloBr.Get());
                    rt->FillEllipse(D2D1::Ellipse(alive[0].pt, r, r), mainBr.Get());
                }
                continue;
            }

            // 2 轮 Chaikin 曲线平滑（保留首尾锚点，拐角丝滑圆润）
            std::vector<SamplePt> smooth = std::move(alive);
            for (int iter = 0; iter < 2 && smooth.size() >= 3 && smooth.size() < 420; ++iter) {
                std::vector<SamplePt> next;
                next.reserve(smooth.size() * 2);
                next.push_back(smooth.front());
                for (size_t k = 0; k + 1 < smooth.size(); ++k) {
                    const auto& a = smooth[k];
                    const auto& b = smooth[k + 1];
                    next.push_back(SamplePt{
                        D2D1::Point2F(0.75f * a.pt.x + 0.25f * b.pt.x, 0.75f * a.pt.y + 0.25f * b.pt.y),
                        0.75f * a.age + 0.25f * b.age
                    });
                    next.push_back(SamplePt{
                        D2D1::Point2F(0.25f * a.pt.x + 0.75f * b.pt.x, 0.25f * a.pt.y + 0.75f * b.pt.y),
                        0.25f * a.age + 0.75f * b.age
                    });
                }
                next.push_back(smooth.back());
                smooth = std::move(next);
            }

            // 计算弧长并生成尾部针尖 → 笔头圆润的锥形半径序列
            const size_t m = smooth.size();
            std::vector<D2D1_POINT_2F> pts(m);
            std::vector<float> arc(m, 0.0f);
            pts[0] = smooth[0].pt;
            for (size_t k = 1; k < m; ++k) {
                pts[k] = smooth[k].pt;
                arc[k] = arc[k - 1] + std::hypot(pts[k].x - pts[k - 1].x, pts[k].y - pts[k - 1].y);
            }
            const float totalLen = arc.back();
            if (totalLen < 0.8f) {
                float r = headR * std::sqrt(tipLife);
                if (r > 0.35f) {
                    rt->FillEllipse(D2D1::Ellipse(pts.back(), r * 1.45f, r * 1.45f), haloBr.Get());
                    rt->FillEllipse(D2D1::Ellipse(pts.back(), r, r), mainBr.Get());
                }
                continue;
            }

            std::vector<float> radii(m, 0.0f);
            for (size_t k = 0; k < m; ++k) {
                float u = arc[k] / totalLen; // 0 = 尾尖, 1 = 笔头
                float life = std::clamp(1.0f - smooth[k].age / kLaserLife, 0.0f, 1.0f);
                float taper = std::pow(u, 1.32f);
                radii[k] = (k == 0) ? 0.0f : (headR * taper * (0.28f + 0.72f * life));
            }
            radii.back() = headR * std::sqrt(tipLife);

            drawTaperedRibbon(pts, radii, haloBr.Get(), 1.28f);
            drawTaperedRibbon(pts, radii, mainBr.Get(), 1.0f);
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
    std::wstring tipBuf;
    float tipCx = 0.0f, tipTopY = 0.0f, tipBotY = 0.0f;
    if (hoverMain_ >= 0 && hoverMain_ < MbCount && barHwnd_) {
        static constexpr StrId kMainTipIds[MbCount] = {
            StrId::PresPass,
            StrId::ToolGroupShape,
            StrId::ToolGroupBrush,
            StrId::ToolGroupMask,
            StrId::PresMagnifier,
            StrId::PresStep,
            StrId::ToolText,
            StrId::ToolWatermark,
            StrId::PresSpotlight,
            StrId::PresBoard,
            StrId::PresLaser,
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
        if (hoverMain_ == MbPass && !passHotkey_.empty()) {
            tipBuf = std::wstring(tip) + L" (" + formatHotkey(passHotkey_) + L")";
            tip = tipBuf.c_str();
        }
        tipCx = static_cast<float>(barScr.left - virtualBounds_.left + (br.left + br.right) / 2);
        const bool subVis = (subBarHwnd_ && IsWindowVisible(subBarHwnd_));
        const bool outVis = (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_));
        if (subBarsBelow_) {
            tipTopY = static_cast<float>(barScr.top - virtualBounds_.top);
            tipBotY = static_cast<float>(barScr.bottom - virtualBounds_.top +
                                         (subVis ? (subBarH_ + px(6.0f)) : 0) +
                                         (outVis ? (outlineBarH_ + px(6.0f)) : 0));
        } else {
            tipTopY = static_cast<float>(outVis
                                         ? (barScr.top - subBarH_ - outlineBarH_ - px(16.0f) - virtualBounds_.top)
                                         : (subVis
                                            ? (barScr.top - subBarH_ - px(10.0f) - virtualBounds_.top)
                                            : (barScr.top - virtualBounds_.top)));
            tipBotY = static_cast<float>(barScr.bottom - virtualBounds_.top);
        }
    } else if (hoverSub_ >= 0 && hoverSub_ < static_cast<int>(subBtns_.size()) && subBarHwnd_) {
        RECT subScr{};
        GetWindowRect(subBarHwnd_, &subScr);
        const RECT& br = subBtns_[hoverSub_].rc;
        tip = subBtns_[hoverSub_].tip;
        tipCx = static_cast<float>(subScr.left - virtualBounds_.left + (br.left + br.right) / 2);
        const bool outVis = (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_));
        if (subBarsBelow_) {
            tipTopY = static_cast<float>(subScr.top - barH_ - px(6.0f) - virtualBounds_.top);
            tipBotY = static_cast<float>(subScr.bottom - virtualBounds_.top + (outVis ? (outlineBarH_ + px(6.0f)) : 0));
        } else {
            tipTopY = static_cast<float>(outVis ? (subScr.top - outlineBarH_ - px(6.0f) - virtualBounds_.top)
                                                : (subScr.top - virtualBounds_.top));
            tipBotY = static_cast<float>(subScr.bottom + barH_ + px(6.0f) - virtualBounds_.top);
        }
    } else if (hoverSlider_ && !draggingSlider_ && subBarHwnd_) {
        RECT subScr{};
        GetWindowRect(subBarHwnd_, &subScr);
        const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
        const Tool effTool = hasSel ? items_[selectedItem_].tool : tool_;
        tip = showingLaserProps()                                     ? tr(StrId::SliderLaser)
            : (!hasSel && !textEditing_ && tool_ == Tool::Spotlight) ? tr(StrId::SliderSpot)
            : (effTool == Tool::Text || effTool == Tool::Watermark || textEditing_) ? tr(StrId::SliderFont)
            : (effTool == Tool::Step)                                ? tr(StrId::SliderStep)
            : (effTool == Tool::Magnifier)                           ? tr(StrId::SliderZoom)
            : (effTool == Tool::Mosaic || effTool == Tool::Blur || effTool == Tool::SmartErase) ? tr(StrId::SliderMask)
                                                                     : tr(StrId::SliderStroke);
        tipCx = static_cast<float>(subScr.left - virtualBounds_.left + (subSliderTrack_.left + subSliderTrack_.right) / 2);
        const bool outVis = (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_));
        if (subBarsBelow_) {
            tipTopY = static_cast<float>(subScr.top - barH_ - px(6.0f) - virtualBounds_.top);
            tipBotY = static_cast<float>(subScr.bottom - virtualBounds_.top + (outVis ? (outlineBarH_ + px(6.0f)) : 0));
        } else {
            tipTopY = static_cast<float>(outVis ? (subScr.top - outlineBarH_ - px(6.0f) - virtualBounds_.top)
                                                : (subScr.top - virtualBounds_.top));
            tipBotY = static_cast<float>(subScr.bottom + barH_ + px(6.0f) - virtualBounds_.top);
        }
    } else if (hoverOutline_ >= 0 && hoverOutline_ < static_cast<int>(outlineBtns_.size()) && outlineBarHwnd_) {
        RECT outScr{};
        GetWindowRect(outlineBarHwnd_, &outScr);
        const RECT& br = outlineBtns_[hoverOutline_].rc;
        tip = outlineBtns_[hoverOutline_].tip;
        tipCx = static_cast<float>(outScr.left - virtualBounds_.left + (br.left + br.right) / 2);
        tipTopY = static_cast<float>(outScr.top - virtualBounds_.top);
        tipBotY = static_cast<float>(outScr.bottom - virtualBounds_.top);
    } else if (hoverOutlineSlider_ && !draggingOutlineSlider_ && outlineBarHwnd_) {
        RECT outScr{};
        GetWindowRect(outlineBarHwnd_, &outScr);
        tip = tr(StrId::SliderOutline);
        tipCx = static_cast<float>(outScr.left - virtualBounds_.left + (outlineSliderTrack_.left + outlineSliderTrack_.right) / 2);
        tipTopY = static_cast<float>(outScr.top - virtualBounds_.top);
        tipBotY = static_cast<float>(outScr.bottom - virtualBounds_.top);
    } else if (hoverWmAngle_ && !draggingWmAngle_ && outlineBarHwnd_) {
        RECT outScr{};
        GetWindowRect(outlineBarHwnd_, &outScr);
        tip = tr(StrId::LblAngle);
        tipCx = static_cast<float>(outScr.left - virtualBounds_.left + (wmAngleTrack_.left + wmAngleTrack_.right) / 2);
        tipTopY = static_cast<float>(outScr.top - virtualBounds_.top);
        tipBotY = static_cast<float>(outScr.bottom - virtualBounds_.top);
    } else if (hoverWmOpacity_ && !draggingWmOpacity_ && outlineBarHwnd_) {
        RECT outScr{};
        GetWindowRect(outlineBarHwnd_, &outScr);
        tip = tr(StrId::LblOpacity);
        tipCx = static_cast<float>(outScr.left - virtualBounds_.left + (wmOpacityTrack_.left + wmOpacityTrack_.right) / 2);
        tipTopY = static_cast<float>(outScr.top - virtualBounds_.top);
        tipBotY = static_cast<float>(outScr.bottom - virtualBounds_.top);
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
                float ty = (subBarsBelow_ || (tipTopY - th - 8.0f * dpi_ < 6.0f * dpi_))
                    ? (tipBotY + 8.0f * dpi_)
                    : (tipTopY - th - 8.0f * dpi_);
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
                if (!desktopSnap_.empty() && hasMagnifierItem()) ensureDesktopSnap(true);
                dirty_ = true;
            } else {
                // GPU 重建失败（TDR 重置中/驱动异常）：无缝回退到 WS_EX_LAYERED 软件画布，绝不永久冻结。
                // 先临时解绑三条工具条的 owner 避免 DestroyWindow(canvasHwnd_) 连带销毁工具条。
                useGpuCanvas_ = false;
                gpuFallbackActive_ = true;
                releaseSurface();
                if (barHwnd_) SetWindowLongPtrW(barHwnd_, GWLP_HWNDPARENT, 0);
                if (subBarHwnd_) SetWindowLongPtrW(subBarHwnd_, GWLP_HWNDPARENT, 0);
                if (outlineBarHwnd_) SetWindowLongPtrW(outlineBarHwnd_, GWLP_HWNDPARENT, 0);
                if (canvasHwnd_) {
                    DestroyWindow(canvasHwnd_);
                    canvasHwnd_ = nullptr;
                }
                DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED;
                if (clickThrough_) exStyle |= WS_EX_TRANSPARENT;
                canvasHwnd_ = CreateWindowExW(
                    exStyle, kPresCanvasClass, L"YGShot Canvas", WS_POPUP,
                    virtualBounds_.left, virtualBounds_.top,
                    rectW(virtualBounds_), rectH(virtualBounds_),
                    nullptr, nullptr, hInst_, this);
                if (canvasHwnd_) {
                    ShowWindow(canvasHwnd_, SW_SHOWNOACTIVATE);
                    if (barHwnd_) SetWindowLongPtrW(barHwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(canvasHwnd_));
                    if (subBarHwnd_) SetWindowLongPtrW(subBarHwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(canvasHwnd_));
                    if (outlineBarHwnd_) SetWindowLongPtrW(outlineBarHwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(canvasHwnd_));
                    ensureSurface();
                    if (!desktopSnap_.empty() && hasMagnifierItem()) ensureDesktopSnap(true);
                    renderCanvas(); // 立即用软件管线画出首帧，跳过末尾 dirty_ = false
                    return;
                } else {
                    stop();
                    return;
                }
            }
        }
    } else {
        if (hrEnd == D2DERR_RECREATE_TARGET) {
            releaseSurface();
            dirty_ = true;
            return;
        }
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
    int x = px(18.0f) + idx * (bw + gap);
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
    HDC mem = acquireBarSurface(barSurf_, dc, barW_, barH_);
    if (!mem) return;

    if (SUCCEEDED(uiRt_->BindDC(mem, &rc))) {
        uiRt_->BeginDraw();
        uiRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        uiRt_->Clear(D2D1::ColorF(0x1E293B, 1.0f));

        ComPtr<ID2D1SolidColorBrush> borderBr = barBrushFor(D2D1::ColorF(0x475569, 0.90f));
        ComPtr<ID2D1SolidColorBrush> hoverBr  = barBrushFor(D2D1::ColorF(0x334155, 0.96f));
        ComPtr<ID2D1SolidColorBrush> activeBr = barBrushFor(D2D1::ColorF(0x0284C7, 0.96f));
        ComPtr<ID2D1SolidColorBrush> passBr   = barBrushFor(D2D1::ColorF(0xD97706, 0.96f));
        ComPtr<ID2D1SolidColorBrush> dotBr    = barBrushFor(D2D1::ColorF(0x94A3B8, 0.90f));
        ComPtr<ID2D1SolidColorBrush> dotActBr = barBrushFor(D2D1::ColorF(0xE0F2FE, 0.96f));

        uiRt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, barW_ - 0.5f, barH_ - 0.5f), borderBr.Get(), 1.0f);

        // 左侧 6 点拖动手柄（提示主工具条可任意拖动）
        {
            float gx0 = 7.0f * dpi_;
            float gx1 = 11.5f * dpi_;
            float gyMid = barH_ * 0.5f;
            float gStep = 5.0f * dpi_;
            float gRad = 1.35f * dpi_;
            ID2D1SolidColorBrush* gBr = draggingBar_ ? dotActBr.Get() : dotBr.Get();
            for (int row = -1; row <= 1; ++row) {
                float gy = gyMid + row * gStep;
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gx0, gy), gRad, gRad), gBr);
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(gx1, gy), gRad, gRad), gBr);
            }
        }

        ComPtr<IDWriteTextFormat> fmt = textFormatFor(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_BOLD,
                                                     DWRITE_FONT_STYLE_NORMAL, 12.5f * dpi_, L"zh-CN",
                                                     DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
        const Tool effTool = hasSel ? items_[selectedItem_].tool : tool_;
        const bool inShape = (effTool == Tool::Rect || effTool == Tool::Ellipse || effTool == Tool::Triangle ||
                              effTool == Tool::Line || effTool == Tool::Arrow || effTool == Tool::Distance ||
                              effTool == Tool::Angle);
        const bool inBrush = (effTool == Tool::Pen || effTool == Tool::Highlighter);
        const bool inMask  = (effTool == Tool::Mosaic || effTool == Tool::Blur || effTool == Tool::SmartErase);

        for (int i = 0; i < MbCount; ++i) {
            RECT r = mainButtonRect(i);
            D2D1_RECT_F br = D2D1::RectF((float)r.left, (float)r.top, (float)r.right, (float)r.bottom);
            bool on = (i == MbPass && clickThrough_) ||
                      (!clickThrough_ && i == MbGroupShape && inShape) ||
                      (!clickThrough_ && i == MbGroupBrush && inBrush) ||
                      (!clickThrough_ && i == MbGroupMask && inMask) ||
                      (!clickThrough_ && i == MbMagnifier && effTool == Tool::Magnifier) ||
                      (!clickThrough_ && i == MbStep && effTool == Tool::Step) ||
                      (!clickThrough_ && i == MbText && effTool == Tool::Text) ||
                      (!clickThrough_ && i == MbWatermark && effTool == Tool::Watermark) ||
                      (!clickThrough_ && i == MbSpotlight && effTool == Tool::Spotlight) ||
                      (i == MbBoard && board_ != BoardMode::Transparent) ||
                      (i == MbLaser && showLaser_) ||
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
                const Tool gTool = (hasSel && inShape) ? effTool : lastShapeTool_;
                int g = (gTool == Tool::Ellipse)  ? 1
                      : (gTool == Tool::Triangle) ? 11
                      : (gTool == Tool::Line)     ? 7
                      : (gTool == Tool::Arrow)    ? 2
                      : (gTool == Tool::Distance) ? 12
                      : (gTool == Tool::Angle)    ? 13 : 0;
                drawVectorGlyphD2D(uiRt_.Get(), br, g, fg, dpi_);
            } else if (i == MbGroupBrush) {
                const Tool gTool = (hasSel && inBrush) ? effTool : lastBrushTool_;
                drawVectorGlyphD2D(uiRt_.Get(), br, (gTool == Tool::Highlighter) ? 4 : 3, fg, dpi_);
            } else if (i == MbGroupMask) {
                const Tool gTool = (hasSel && inMask) ? effTool : lastMaskTool_;
                int mg = (gTool == Tool::SmartErase) ? 15 : ((gTool == Tool::Blur) ? 6 : 5);
                drawVectorGlyphD2D(uiRt_.Get(), br, mg, fg, dpi_);
            } else if (i == MbMagnifier) {
                drawVectorGlyphD2D(uiRt_.Get(), br, 8, fg, dpi_);
            } else if (i == MbWatermark) {
                drawVectorGlyphD2D(uiRt_.Get(), br, 14, fg, dpi_);
            } else if (i == MbStep) {
                ComPtr<ID2D1SolidColorBrush> fgBr = barBrushFor(fg);
                float cx = (br.left + br.right) * 0.5f, cy = (br.top + br.bottom) * 0.5f;
                float rad = 7.4f * dpi_;
                uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), fgBr.Get(), 1.6f * dpi_);
                ComPtr<IDWriteTextFormat> nfmt = textFormatFor(L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD,
                                                               DWRITE_FONT_STYLE_NORMAL, 10.5f * dpi_, L"en-US",
                                                               DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (nfmt) {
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
                ComPtr<ID2D1SolidColorBrush> fgBr = barBrushFor(fg);
                size_t llen = wcslen(lbl);
                if (llen >= 2) {
                    ComPtr<IDWriteTextFormat> sfmt = textFormatFor(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_BOLD,
                                                                   DWRITE_FONT_STYLE_NORMAL, 10.5f * dpi_, L"en-US",
                                                                   DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    if (sfmt) {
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
        if (uiRt_->EndDraw() == D2DERR_RECREATE_TARGET) { discardUiRt(); }
    }

    BitBlt(dc, 0, 0, barW_, barH_, mem, 0, 0, SRCCOPY);
}

void PresenterSession::drawSubBar(HDC dc) {
    if (!uiRt_ && !ensureSurface()) return;
    RECT rc{ 0, 0, subBarW_, subBarH_ };
    HDC mem = acquireBarSurface(subBarSurf_, dc, subBarW_, subBarH_);
    if (!mem) return;

    if (SUCCEEDED(uiRt_->BindDC(mem, &rc))) {
        uiRt_->BeginDraw();
        uiRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        uiRt_->Clear(D2D1::ColorF(0x1E293B, 1.0f));

        ComPtr<ID2D1SolidColorBrush> borderBr = barBrushFor(D2D1::ColorF(0x475569, 0.90f));
        ComPtr<ID2D1SolidColorBrush> hoverBr  = barBrushFor(D2D1::ColorF(0x334155, 0.96f));
        ComPtr<ID2D1SolidColorBrush> activeBr = barBrushFor(D2D1::ColorF(0x0284C7, 0.96f));
        ComPtr<ID2D1SolidColorBrush> dotBr    = barBrushFor(D2D1::ColorF(0xE2E8F0, 1.0f));
        ComPtr<ID2D1SolidColorBrush> ringBr   = barBrushFor(D2D1::ColorF(0x38BDF8, 1.0f));

        uiRt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, subBarW_ - 0.5f, subBarH_ - 0.5f), borderBr.Get(), 1.0f);

        ComPtr<IDWriteTextFormat> lblFmt = textFormatFor(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL,
                                                        DWRITE_FONT_STYLE_NORMAL, 11.5f * dpi_, L"zh-CN",
                                                        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
        const bool selIsText = hasSel && items_[selectedItem_].tool == Tool::Text;
        const bool inLaser = showingLaserProps();
        const bool inWm = !inLaser && !textEditing_ && !hasSel && tool_ == Tool::Watermark;
        const Tool effTool = hasSel ? items_[selectedItem_].tool : tool_;
        const uint32_t curCol = inLaser ? laserColor_ : (inWm ? activeWmColor_ : (hasSel ? items_[selectedItem_].colorRgb : colorFor(tool_)));
        const bool curBold    = textEditing_ ? activeBold_    : (selIsText ? items_[selectedItem_].bold    : activeBold_);
        const bool curItalic  = textEditing_ ? activeItalic_  : (selIsText ? items_[selectedItem_].italic  : activeItalic_);
        const bool curOutline = textEditing_ ? activeOutline_ : (selIsText ? items_[selectedItem_].outline : activeOutline_);

        if (inLaser && lblFmt) {
            const wchar_t* lLbl = tr(StrId::GlyphLaser);
            uiRt_->DrawTextW(lLbl, static_cast<UINT32>(wcslen(lLbl)), lblFmt.Get(),
                             D2D1::RectF(6.0f * dpi_, 0.0f, 36.0f * dpi_, (float)subBarH_), dotBr.Get());
        } else if (!hasSel && !textEditing_ && tool_ == Tool::Spotlight && lblFmt) {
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
                b.id == SubBtnId::ToolTriangle || b.id == SubBtnId::ToolLine ||
                b.id == SubBtnId::ToolArrow || b.id == SubBtnId::ToolDistance ||
                b.id == SubBtnId::ToolAngle ||
                b.id == SubBtnId::ToolPen || b.id == SubBtnId::ToolHighlighter ||
                b.id == SubBtnId::ToolMosaic || b.id == SubBtnId::ToolBlur || b.id == SubBtnId::ToolSmartErase ||
                b.id == SubBtnId::MaskBrush || b.id == SubBtnId::MaskRect ||
                b.id == SubBtnId::MagCircle || b.id == SubBtnId::MagRect) {
                bool curBrush = hasSel
                    ? (!items_[selectedItem_].pts.empty() &&
                       (items_[selectedItem_].tool == Tool::Mosaic ||
                        items_[selectedItem_].tool == Tool::Blur ||
                        items_[selectedItem_].tool == Tool::SmartErase))
                    : maskBrushMode_;
                bool curMagRect = (hasSel && items_[selectedItem_].tool == Tool::Magnifier)
                                ? items_[selectedItem_].magnifierRect : magnifierRectMode_;
                bool on = (b.id == SubBtnId::ToolRect        && effTool == Tool::Rect) ||
                          (b.id == SubBtnId::ToolEllipse     && effTool == Tool::Ellipse) ||
                          (b.id == SubBtnId::ToolTriangle    && effTool == Tool::Triangle) ||
                          (b.id == SubBtnId::ToolLine        && effTool == Tool::Line) ||
                          (b.id == SubBtnId::ToolArrow       && effTool == Tool::Arrow) ||
                          (b.id == SubBtnId::ToolDistance    && effTool == Tool::Distance) ||
                          (b.id == SubBtnId::ToolAngle       && effTool == Tool::Angle) ||
                          (b.id == SubBtnId::ToolPen         && effTool == Tool::Pen) ||
                          (b.id == SubBtnId::ToolHighlighter && effTool == Tool::Highlighter) ||
                          (b.id == SubBtnId::ToolMosaic      && effTool == Tool::Mosaic) ||
                          (b.id == SubBtnId::ToolBlur        && effTool == Tool::Blur) ||
                          (b.id == SubBtnId::ToolSmartErase  && effTool == Tool::SmartErase) ||
                          (b.id == SubBtnId::MaskBrush       && curBrush) ||
                          (b.id == SubBtnId::MaskRect        && !curBrush) ||
                          (b.id == SubBtnId::MagCircle       && !curMagRect) ||
                          (b.id == SubBtnId::MagRect         && curMagRect);
                if (on) uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), activeBr.Get());
                else if (hov) uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), hoverBr.Get());

                int glyph = (b.id == SubBtnId::ToolRect || b.id == SubBtnId::MagRect) ? 0
                          : (b.id == SubBtnId::ToolEllipse || b.id == SubBtnId::MagCircle) ? 1
                          : (b.id == SubBtnId::ToolTriangle) ? 11
                          : (b.id == SubBtnId::ToolLine) ? 7
                          : (b.id == SubBtnId::ToolArrow) ? 2
                          : (b.id == SubBtnId::ToolDistance) ? 12
                          : (b.id == SubBtnId::ToolAngle) ? 13
                          : (b.id == SubBtnId::ToolPen) ? 3
                          : (b.id == SubBtnId::ToolHighlighter) ? 4
                          : (b.id == SubBtnId::ToolMosaic) ? 5
                          : (b.id == SubBtnId::ToolBlur) ? 6
                          : (b.id == SubBtnId::ToolSmartErase) ? 15
                          : (b.id == SubBtnId::MaskBrush) ? 9 : 10;
                drawVectorGlyphD2D(uiRt_.Get(), br, glyph, D2D1::ColorF(0xF1F5F9), dpi_);
            } else if (b.id == SubBtnId::WatermarkText) {
                ComPtr<ID2D1SolidColorBrush> boxBg = barBrushFor(wmEditing_ ? D2D1::ColorF(0x0F172A, 0.94f)
                                                           : (hov ? D2D1::ColorF(0x334155, 0.98f) : D2D1::ColorF(0x0F172A, 0.60f)));
                ComPtr<ID2D1SolidColorBrush> boxBd = barBrushFor((wmEditing_ || hov) ? D2D1::ColorF(0x38BDF8, 1.0f) : D2D1::ColorF(0x64748B, 0.85f));
                uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), boxBg.Get());
                uiRt_->DrawRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), boxBd.Get(), (wmEditing_ ? 1.5f : 1.0f) * dpi_);

                std::wstring disp = wmEditing_ ? wmEditBuf_ : activeWmText_;
                if (wmEditing_ && !wmImeComp_.empty()) {
                    size_t pos = std::min(wmEditCaret_, disp.size());
                    disp.insert(pos, wmImeComp_);
                }
                ComPtr<IDWriteTextFormat> tf;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                             11.5f * dpi_, L"zh-CN", &tf))) {
                    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    D2D1_RECT_F trc = D2D1::RectF(br.left + 6.0f * dpi_, br.top, br.right - 6.0f * dpi_, br.bottom);
                    float tw = std::max(4.0f, trc.right - trc.left);
                    float th = std::max(4.0f, trc.bottom - trc.top);
                    ComPtr<IDWriteTextLayout> eLayout;
                    if (SUCCEEDED(gfx().dwrite->CreateTextLayout(disp.c_str(), static_cast<UINT32>(disp.size()),
                                                                 tf.Get(), tw, th, &eLayout)) && eLayout) {
                        if (wmEditing_) {
                            const size_t s0 = std::min(std::min(wmEditAnchor_, wmEditCaret_), wmEditBuf_.size());
                            const size_t s1 = std::min(std::max(wmEditAnchor_, wmEditCaret_), wmEditBuf_.size());
                            if (s1 > s0 && wmImeComp_.empty()) {
                                DWRITE_HIT_TEST_METRICS htm[4]{};
                                UINT32 cnt = 0;
                                if (SUCCEEDED(eLayout->HitTestTextRange(static_cast<UINT32>(s0), static_cast<UINT32>(s1 - s0),
                                                                        trc.left, trc.top, htm, ARRAYSIZE(htm), &cnt)) && cnt > 0) {
                                    ComPtr<ID2D1SolidColorBrush> selBr;
                                    if (SUCCEEDED(uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.38f), &selBr))) {
                                        for (UINT32 k = 0; k < cnt; ++k) {
                                            uiRt_->FillRectangle(D2D1::RectF(htm[k].left, htm[k].top + 1.0f * dpi_,
                                                                             std::min(trc.right, htm[k].left + htm[k].width),
                                                                             htm[k].top + htm[k].height - 1.0f * dpi_),
                                                                 selBr.Get());
                                        }
                                    }
                                }
                            }
                        }
                        uiRt_->DrawTextLayout(D2D1::Point2F(trc.left, trc.top), eLayout.Get(), dotBr.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                        if (wmEditing_ && (((GetTickCount64() - wmBlinkBase_) / 530) % 2) == 0) {
                            float cxPos = 0.0f, cyPos = 0.0f;
                            DWRITE_HIT_TEST_METRICS chm{};
                            size_t cIdx = std::min(wmEditCaret_ + wmImeComp_.size(), disp.size());
                            if (disp.empty()) {
                                cxPos = 0.0f;
                                cyPos = th * 0.2f;
                                chm.height = th * 0.6f;
                            } else {
                                eLayout->HitTestTextPosition(static_cast<UINT32>(cIdx), FALSE, &cxPos, &cyPos, &chm);
                            }
                            float x = std::clamp(trc.left + cxPos, trc.left + 1.0f * dpi_, trc.right - 1.0f * dpi_);
                            float y0 = trc.top + std::max(3.0f * dpi_, cyPos);
                            float y1 = trc.top + std::min(th - 3.0f * dpi_, cyPos + std::max(11.0f * dpi_, chm.height));
                            uiRt_->DrawLine(D2D1::Point2F(x, y0), D2D1::Point2F(x, y1), boxBd.Get(), std::max(1.5f, 1.6f * dpi_));
                        }
                    }
                }
            } else if (b.id == SubBtnId::TextFont) {
                ComPtr<ID2D1SolidColorBrush> boxBg   = barBrushFor(hov ? D2D1::ColorF(0x334155, 0.98f) : D2D1::ColorF(0x0F172A, 0.60f));
                ComPtr<ID2D1SolidColorBrush> boxBd   = barBrushFor(hov ? D2D1::ColorF(0x38BDF8, 0.95f) : D2D1::ColorF(0x64748B, 0.85f));
                ComPtr<ID2D1SolidColorBrush> arrowBr = barBrushFor(D2D1::ColorF(0xCBD5E1, 0.95f));
                uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), boxBg.Get());
                uiRt_->DrawRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_), boxBd.Get(), 1.0f * dpi_);

                const std::wstring& curFam = inWm ? activeWmFontFamily_
                                           : (textEditing_ ? activeFontFamily_
                                                           : (selIsText ? items_[selectedItem_].fontFamily : activeFontFamily_));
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
                DWRITE_FONT_WEIGHT wt = (b.id == SubBtnId::TextBold) ? DWRITE_FONT_WEIGHT_EXTRA_BOLD : DWRITE_FONT_WEIGHT_BOLD;
                DWRITE_FONT_STYLE st  = (b.id == SubBtnId::TextItalic) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
                ComPtr<IDWriteTextFormat> tf = textFormatFor(L"Microsoft YaHei UI", wt, st, 12.0f * dpi_, L"zh-CN",
                                                             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (tf) {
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
                    ComPtr<ID2D1SolidColorBrush> sb = barBrushFor(colorFromRGB(seg[k]));
                    uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + offs[k].x, cy + offs[k].y), sr, sr), sb.Get());
                }
                ComPtr<ID2D1SolidColorBrush> mb = barBrushFor(colorFromRGB(curCol));
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.48f, r * 0.48f), mb.Get());
                bool customSel = !inPal(curCol);
                uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 1.2f * dpi_, r + 1.2f * dpi_),
                                   customSel ? ringBr.Get() : dotBr.Get(),
                                   customSel ? (1.9f * dpi_) : (1.0f * dpi_));
            } else {
                ComPtr<ID2D1SolidColorBrush> cb = barBrushFor(colorFromRGB(b.rgb));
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
            const bool isZoomSlider = !inLaser && (selIsMag || (!hasSel && !textEditing_ && tool_ == Tool::Magnifier));
            const bool inMaskGroup = (effTool == Tool::Mosaic || effTool == Tool::Blur || effTool == Tool::SmartErase);
            float minV = 1.0f, maxV = inMaskGroup ? kMaxMaskStrength : 40.0f;
            float curV = strokeWFor(tool_);
            if (hasSel) {
                const auto& it = items_[selectedItem_];
                curV = (it.tool == Tool::Mosaic || it.tool == Tool::Blur) ? it.maskStrength : it.width;
            }
            if (inLaser) { minV = 2.0f; maxV = 16.0f; curV = laserWidth_; }
            else if (inWm) { minV = kMinFontSize; maxV = kMaxFontSize; curV = activeWmFontSize_; }
            else if (!hasSel && !textEditing_ && tool_ == Tool::Spotlight) { minV = 70.0f; maxV = 380.0f; curV = spotlightRadius_; }
            else if (isZoomSlider) {
                minV = kMinZoom; maxV = kMaxZoom;
                curV = selIsMag ? items_[selectedItem_].zoom : activeZoom_;
            } else if (textEditing_ || selIsText || (!hasSel && tool_ == Tool::Text)) {
                minV = kMinFontSize; maxV = kMaxFontSize;
                curV = selIsText ? items_[selectedItem_].fontSize : activeFontSize_;
            }
            float clamped = std::clamp(curV, minV, maxV);
            float ratio = (clamped - minV) / (maxV - minV);
            D2D1_RECT_F tr = D2D1::RectF((float)subSliderTrack_.left, (float)subSliderTrack_.top,
                                         (float)subSliderTrack_.right, (float)subSliderTrack_.bottom);
            float thumbX = tr.left + (tr.right - tr.left) * ratio;
            float midY = (tr.top + tr.bottom) * 0.5f;
            float trR = (tr.bottom - tr.top) * 0.5f;

            ComPtr<ID2D1SolidColorBrush> railBr  = barBrushFor(D2D1::ColorF(0x475569, 0.95f));
            ComPtr<ID2D1SolidColorBrush> fillBr  = barBrushFor(D2D1::ColorF(0x22C55E, 0.98f));
            ComPtr<ID2D1SolidColorBrush> thumbBr = barBrushFor(D2D1::ColorF(0xF8FAFC, 1.0f));

            uiRt_->FillRoundedRectangle(D2D1::RoundedRect(tr, trR, trR), railBr.Get());
            D2D1_RECT_F filled = D2D1::RectF(tr.left, tr.top, std::max(tr.left + trR * 2.0f, thumbX), tr.bottom);
            uiRt_->FillRoundedRectangle(D2D1::RoundedRect(filled, trR, trR), fillBr.Get());

            bool slActive = draggingSlider_ || hoverSlider_;
            float thumbR = slActive ? (7.2f * dpi_) : (6.2f * dpi_);
            if (slActive) {
                ComPtr<ID2D1SolidColorBrush> haloBr = barBrushFor(D2D1::ColorF(0x22C55E, 0.30f));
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
        if (uiRt_->EndDraw() == D2DERR_RECREATE_TARGET) { discardUiRt(); }
    }

    BitBlt(dc, 0, 0, subBarW_, subBarH_, mem, 0, 0, SRCCOPY);
}

void PresenterSession::drawOutlineBar(HDC dc) {
    if (!uiRt_ && !ensureSurface()) return;
    if (outlineBarW_ <= 0 || outlineBarH_ <= 0) return;
    RECT rc{ 0, 0, outlineBarW_, outlineBarH_ };
    HDC mem = acquireBarSurface(outlineSurf_, dc, outlineBarW_, outlineBarH_);
    if (!mem) return;

    if (SUCCEEDED(uiRt_->BindDC(mem, &rc))) {
        uiRt_->BeginDraw();
        uiRt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        uiRt_->Clear(D2D1::ColorF(0x1E293B, 1.0f));

        ComPtr<ID2D1SolidColorBrush> borderBr = barBrushFor(D2D1::ColorF(0x475569, 0.90f));
        ComPtr<ID2D1SolidColorBrush> dotBr    = barBrushFor(D2D1::ColorF(0xE2E8F0, 1.0f));
        ComPtr<ID2D1SolidColorBrush> ringBr   = barBrushFor(D2D1::ColorF(0x38BDF8, 1.0f));
        uiRt_->DrawRectangle(D2D1::RectF(0.5f, 0.5f, outlineBarW_ - 0.5f, outlineBarH_ - 0.5f), borderBr.Get(), 1.0f);

        ComPtr<IDWriteTextFormat> lblFmt = textFormatFor(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL,
                                                        DWRITE_FONT_STYLE_NORMAL, 11.5f * dpi_, L"zh-CN",
                                                        DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        if (thirdBarIsDist_) {
            const bool selIsDist = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                                    items_[selectedItem_].tool == Tool::Distance);
            const DistanceUnit curUnit = selIsDist ? items_[selectedItem_].distUnit : activeDistUnit_;
            const int curDec = selIsDist ? items_[selectedItem_].distDecimals : activeDistDecimals_;
            const bool curHasVal = selIsDist ? items_[selectedItem_].distHasCustom : activeDistHasCustom_;
            const double curVal = selIsDist ? items_[selectedItem_].distCustomValue : activeDistCustomVal_;
            const bool isMoreUnit = (curUnit != DistanceUnit::Mm && curUnit != DistanceUnit::Cm &&
                                     curUnit != DistanceUnit::M  && curUnit != DistanceUnit::Km);
            static constexpr StrId kDecStrs[4] = {
                StrId::DistDec0, StrId::DistDec1, StrId::DistDec2, StrId::DistDec3
            };

            ComPtr<ID2D1SolidColorBrush> boxBg   = barBrushFor(D2D1::ColorF(0x0F172A, 0.60f));
            ComPtr<ID2D1SolidColorBrush> hoverBr = barBrushFor(D2D1::ColorF(0x334155, 0.96f));
            ComPtr<ID2D1SolidColorBrush> activeBr = barBrushFor(D2D1::ColorF(0x0284C7, 0.96f));
            ComPtr<ID2D1SolidColorBrush> boxBd   = barBrushFor(D2D1::ColorF(0x64748B, 0.85f));
            ComPtr<ID2D1SolidColorBrush> arrowBr = barBrushFor(D2D1::ColorF(0xCBD5E1, 0.95f));

            for (size_t i = 0; i < outlineBtns_.size(); ++i) {
                const auto& b = outlineBtns_[i];
                D2D1_RECT_F br = D2D1::RectF((float)b.rc.left, (float)b.rc.top, (float)b.rc.right, (float)b.rc.bottom);
                const bool hov = (hoverOutline_ == static_cast<int>(i));
                if (b.id == SubBtnId::DistCustom || b.id == SubBtnId::DistDecimals) {
                    const bool editingBarBox = (b.id == SubBtnId::DistCustom && distEditing_ && distEditInBar_);
                    const bool editingSyncBox = (b.id == SubBtnId::DistCustom && distEditing_ && !distEditInBar_);
                    ComPtr<ID2D1SolidColorBrush> editBoxBg, editBoxBd;
                    uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.92f), &editBoxBg);
                    uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &editBoxBd);
                    uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                                editingBarBox ? editBoxBg.Get() : (hov ? hoverBr.Get() : boxBg.Get()));
                    uiRt_->DrawRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                                (editingBarBox || editingSyncBox) ? editBoxBd.Get()
                                                : ((hov || (b.id == SubBtnId::DistCustom && curHasVal)) ? ringBr.Get() : boxBd.Get()),
                                                (editingBarBox ? 1.5f : 1.0f) * dpi_);
                    std::wstring txt;
                    if (b.id == SubBtnId::DistCustom) {
                        if (editingBarBox) {
                            txt = distEditBuf_;
                        } else if (editingSyncBox) {
                            txt = distEditBuf_.empty() ? std::wstring(tr(StrId::DistAuto)) : distEditBuf_;
                        } else {
                            txt = curHasVal ? formatDistanceShortNumber(curVal) : std::wstring(tr(StrId::DistAuto));
                        }
                    } else {
                        txt = std::wstring(tr(kDecStrs[std::clamp(curDec, 0, 3)]));
                    }
                    if (editingBarBox && lblFmt) {
                        D2D1_RECT_F trc = D2D1::RectF(br.left + 4.0f * dpi_, br.top, br.right - 4.0f * dpi_, br.bottom);
                        ComPtr<IDWriteTextLayout> eLayout;
                        float tw = std::max(4.0f, trc.right - trc.left);
                        float th = std::max(4.0f, trc.bottom - trc.top);
                        if (SUCCEEDED(gfx().dwrite->CreateTextLayout(txt.c_str(), static_cast<UINT32>(txt.size()),
                                                                     lblFmt.Get(), tw, th, &eLayout)) && eLayout) {
                            const size_t s0 = std::min(std::min(distEditAnchor_, distEditCaret_), txt.size());
                            const size_t s1 = std::min(std::max(distEditAnchor_, distEditCaret_), txt.size());
                            if (s1 > s0 && !txt.empty()) {
                                DWRITE_HIT_TEST_METRICS htm[4]{};
                                UINT32 cnt = 0;
                                if (SUCCEEDED(eLayout->HitTestTextRange(static_cast<UINT32>(s0), static_cast<UINT32>(s1 - s0),
                                                                        trc.left, trc.top, htm, ARRAYSIZE(htm), &cnt)) && cnt > 0) {
                                    ComPtr<ID2D1SolidColorBrush> selBr;
                                    if (SUCCEEDED(uiRt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.38f), &selBr))) {
                                        for (UINT32 k = 0; k < cnt; ++k) {
                                            uiRt_->FillRectangle(D2D1::RectF(htm[k].left, htm[k].top + 1.0f * dpi_,
                                                                             htm[k].left + htm[k].width,
                                                                             htm[k].top + htm[k].height - 1.0f * dpi_),
                                                                 selBr.Get());
                                        }
                                    }
                                }
                            }
                            uiRt_->DrawTextLayout(D2D1::Point2F(trc.left, trc.top), eLayout.Get(), dotBr.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                            if ((((GetTickCount64() - distBlinkBase_) / 530) % 2) == 0) {
                                float cx = 0.0f, cy = 0.0f;
                                DWRITE_HIT_TEST_METRICS chm{};
                                size_t cIdx = std::min(distEditCaret_, txt.size());
                                if (txt.empty()) {
                                    cx = tw * 0.5f;
                                    cy = th * 0.2f;
                                    chm.height = th * 0.6f;
                                } else {
                                    eLayout->HitTestTextPosition(static_cast<UINT32>(cIdx), FALSE, &cx, &cy, &chm);
                                }
                                float x = std::clamp(trc.left + cx, trc.left + 1.0f * dpi_, trc.right - 1.0f * dpi_);
                                float y0 = trc.top + std::max(3.0f * dpi_, cy);
                                float y1 = trc.top + std::min(th - 3.0f * dpi_, cy + std::max(11.0f * dpi_, chm.height));
                                uiRt_->DrawLine(D2D1::Point2F(x, y0), D2D1::Point2F(x, y1), editBoxBd.Get(), std::max(1.5f, 1.6f * dpi_));
                            }
                        }
                    } else if (lblFmt) {
                        D2D1_RECT_F trc = (b.id == SubBtnId::DistDecimals)
                            ? D2D1::RectF(br.left + 4.0f * dpi_, br.top, br.right - 14.0f * dpi_, br.bottom)
                            : br;
                        uiRt_->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), lblFmt.Get(), trc, dotBr.Get());
                    }
                    if (b.id == SubBtnId::DistDecimals) {
                        float ax = br.right - 8.5f * dpi_;
                        float ay = (br.top + br.bottom) * 0.5f - 1.5f * dpi_;
                        ComPtr<ID2D1PathGeometry> tri;
                        ComPtr<ID2D1GeometrySink> sink;
                        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                            sink->BeginFigure(D2D1::Point2F(ax - 3.0f * dpi_, ay), D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddLine(D2D1::Point2F(ax + 3.0f * dpi_, ay));
                            sink->AddLine(D2D1::Point2F(ax, ay + 3.5f * dpi_));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sink->Close();
                            uiRt_->FillGeometry(tri.Get(), arrowBr.Get());
                        }
                    }
                } else {
                    bool on = (b.id == SubBtnId::DistUnitMm   && curUnit == DistanceUnit::Mm) ||
                              (b.id == SubBtnId::DistUnitCm   && curUnit == DistanceUnit::Cm) ||
                              (b.id == SubBtnId::DistUnitM    && curUnit == DistanceUnit::M) ||
                              (b.id == SubBtnId::DistUnitKm   && curUnit == DistanceUnit::Km) ||
                              (b.id == SubBtnId::DistUnitMore && isMoreUnit);
                    uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                                on ? activeBr.Get() : (hov ? hoverBr.Get() : boxBg.Get()));
                    uiRt_->DrawRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                                on ? ringBr.Get() : boxBd.Get(), 0.9f * dpi_);
                    const wchar_t* ulbl = (b.id == SubBtnId::DistUnitMm) ? L"mm"
                                        : (b.id == SubBtnId::DistUnitCm) ? L"cm"
                                        : (b.id == SubBtnId::DistUnitM)  ? L"m"
                                        : (b.id == SubBtnId::DistUnitKm) ? L"km"
                                        : (isMoreUnit ? distanceUnitLabel(curUnit) : L"⋮");
                    if (lblFmt) {
                        uiRt_->DrawTextW(ulbl, static_cast<UINT32>(wcslen(ulbl)), lblFmt.Get(), br, dotBr.Get());
                    }
                }
            }
            if (uiRt_->EndDraw() == D2DERR_RECREATE_TARGET) { discardUiRt(); }
            BitBlt(dc, 0, 0, outlineBarW_, outlineBarH_, mem, 0, 0, SRCCOPY);
            return;
        }

        if (thirdBarIsAngle_) {
            const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
            const bool selIsAngle = hasSel && items_[selectedItem_].tool == Tool::Angle;
            const AngleRange curRange = selIsAngle ? items_[selectedItem_].angleRange : activeAngleRange_;
            const AngleUnit curUnit = selIsAngle ? items_[selectedItem_].angleUnit : activeAngleUnit_;
            const int curDec = selIsAngle ? items_[selectedItem_].angleDecimals : activeAngleDecimals_;
            static constexpr StrId kDecStrs[4] = {
                StrId::DistDec0, StrId::DistDec1, StrId::DistDec2, StrId::DistDec3
            };

            ComPtr<ID2D1SolidColorBrush> boxBg   = barBrushFor(D2D1::ColorF(0x0F172A, 0.60f));
            ComPtr<ID2D1SolidColorBrush> hoverBr = barBrushFor(D2D1::ColorF(0x334155, 0.96f));
            ComPtr<ID2D1SolidColorBrush> activeBr = barBrushFor(D2D1::ColorF(0x0284C7, 0.96f));
            ComPtr<ID2D1SolidColorBrush> boxBd   = barBrushFor(D2D1::ColorF(0x64748B, 0.85f));
            ComPtr<ID2D1SolidColorBrush> arrowBr = barBrushFor(D2D1::ColorF(0xCBD5E1, 0.95f));

            for (size_t i = 0; i < outlineBtns_.size(); ++i) {
                const auto& b = outlineBtns_[i];
                D2D1_RECT_F br = D2D1::RectF((float)b.rc.left, (float)b.rc.top, (float)b.rc.right, (float)b.rc.bottom);
                const bool hov = (hoverOutline_ == static_cast<int>(i));
                if (b.id == SubBtnId::AngleDecimals) {
                    uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                                hov ? hoverBr.Get() : boxBg.Get());
                    uiRt_->DrawRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                                hov ? ringBr.Get() : boxBd.Get(), 1.0f * dpi_);
                    std::wstring txt = tr(kDecStrs[std::clamp(curDec, 0, 3)]);
                    if (lblFmt) {
                        D2D1_RECT_F trc = D2D1::RectF(br.left + 4.0f * dpi_, br.top, br.right - 14.0f * dpi_, br.bottom);
                        uiRt_->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), lblFmt.Get(), trc, dotBr.Get());
                    }
                    float ax = br.right - 8.5f * dpi_;
                    float ay = (br.top + br.bottom) * 0.5f - 1.5f * dpi_;
                    ComPtr<ID2D1PathGeometry> tri;
                    ComPtr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                        sink->BeginFigure(D2D1::Point2F(ax - 3.0f * dpi_, ay), D2D1_FIGURE_BEGIN_FILLED);
                        sink->AddLine(D2D1::Point2F(ax + 3.0f * dpi_, ay));
                        sink->AddLine(D2D1::Point2F(ax, ay + 3.5f * dpi_));
                        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        sink->Close();
                        uiRt_->FillGeometry(tri.Get(), arrowBr.Get());
                    }
                } else {
                    bool on = (b.id == SubBtnId::Angle360 && curRange == AngleRange::Deg360) ||
                              (b.id == SubBtnId::Angle180 && curRange == AngleRange::Deg180) ||
                              (b.id == SubBtnId::AngleDeg && curUnit == AngleUnit::Degree) ||
                              (b.id == SubBtnId::AngleRad && curUnit == AngleUnit::Radian);
                    uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                                on ? activeBr.Get() : (hov ? hoverBr.Get() : boxBg.Get()));
                    uiRt_->DrawRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                                on ? ringBr.Get() : boxBd.Get(), 0.9f * dpi_);
                    const wchar_t* albl = (b.id == SubBtnId::Angle360) ? L"360°"
                                        : (b.id == SubBtnId::Angle180) ? L"180°"
                                        : (b.id == SubBtnId::AngleDeg) ? L"°"
                                                                       : L"rad";
                    if (lblFmt) {
                        uiRt_->DrawTextW(albl, static_cast<UINT32>(wcslen(albl)), lblFmt.Get(), br, dotBr.Get());
                    }
                }
            }
            if (uiRt_->EndDraw() == D2DERR_RECREATE_TARGET) { discardUiRt(); }
            BitBlt(dc, 0, 0, outlineBarW_, outlineBarH_, mem, 0, 0, SRCCOPY);
            return;
        }

        if (thirdBarIsWm_) {
            auto drawWmSlider = [&](const wchar_t* tag, const RECT& trackRc, float val, float mn, float mx,
                                    bool active, const wchar_t* fmtSuffix) {
                D2D1_RECT_F tr = D2D1::RectF((float)trackRc.left, (float)trackRc.top,
                                             (float)trackRc.right, (float)trackRc.bottom);
                if (lblFmt) {
                    D2D1_RECT_F lr = D2D1::RectF(tr.left - 34.0f * dpi_, 0.0f, tr.left - 4.0f * dpi_, (float)outlineBarH_);
                    uiRt_->DrawTextW(tag, static_cast<UINT32>(wcslen(tag)), lblFmt.Get(), lr, dotBr.Get());
                }
                float clamped = std::clamp(val, mn, mx);
                float ratio = (clamped - mn) / (mx - mn);
                float thumbX = tr.left + (tr.right - tr.left) * ratio;
                float midY = (tr.top + tr.bottom) * 0.5f;
                float trR = (tr.bottom - tr.top) * 0.5f;
                ComPtr<ID2D1SolidColorBrush> railBr  = barBrushFor(D2D1::ColorF(0x475569, 0.95f));
                ComPtr<ID2D1SolidColorBrush> fillBr  = barBrushFor(D2D1::ColorF(0x22C55E, 0.98f));
                ComPtr<ID2D1SolidColorBrush> thumbBr = barBrushFor(D2D1::ColorF(0xF8FAFC, 1.0f));
                uiRt_->FillRoundedRectangle(D2D1::RoundedRect(tr, trR, trR), railBr.Get());
                D2D1_RECT_F filled = D2D1::RectF(tr.left, tr.top, std::max(tr.left + trR * 2.0f, thumbX), tr.bottom);
                uiRt_->FillRoundedRectangle(D2D1::RoundedRect(filled, trR, trR), fillBr.Get());
                float thumbR = active ? (7.2f * dpi_) : (6.2f * dpi_);
                if (active) {
                    ComPtr<ID2D1SolidColorBrush> haloBr = barBrushFor(D2D1::ColorF(0x22C55E, 0.30f));
                    uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR + 3.0f * dpi_, thumbR + 3.0f * dpi_), haloBr.Get());
                }
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR, thumbR), thumbBr.Get());
                uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR, thumbR), fillBr.Get(), 1.6f * dpi_);
                wchar_t vbuf[24]{};
                swprintf_s(vbuf, L"%d%s", static_cast<int>(std::lround(clamped)), fmtSuffix);
                if (lblFmt) {
                    D2D1_RECT_F vr = D2D1::RectF(tr.right + 6.0f * dpi_, 0.0f, tr.right + 42.0f * dpi_, (float)outlineBarH_);
                    uiRt_->DrawTextW(vbuf, static_cast<UINT32>(wcslen(vbuf)), lblFmt.Get(), vr, dotBr.Get());
                }
            };
            drawWmSlider(tr(StrId::LblAngle), wmAngleTrack_, activeWmAngle_, -180.0f, 180.0f,
                         draggingWmAngle_ || hoverWmAngle_, L"°");
            drawWmSlider(tr(StrId::LblOpacity), wmOpacityTrack_, activeWmOpacity_ * 100.0f, 5.0f, 100.0f,
                         draggingWmOpacity_ || hoverWmOpacity_, L"%");

            ComPtr<ID2D1SolidColorBrush> boxBg   = barBrushFor(D2D1::ColorF(0x0F172A, 0.60f));
            ComPtr<ID2D1SolidColorBrush> hoverBr = barBrushFor(D2D1::ColorF(0x334155, 0.96f));
            ComPtr<ID2D1SolidColorBrush> boxBd   = barBrushFor(D2D1::ColorF(0x64748B, 0.85f));
            ComPtr<ID2D1SolidColorBrush> clrFg   = barBrushFor(D2D1::ColorF(0xFCA5A5, 1.0f));
            for (size_t i = 0; i < outlineBtns_.size(); ++i) {
                const auto& b = outlineBtns_[i];
                if (b.id != SubBtnId::WatermarkClear) continue;
                D2D1_RECT_F br = D2D1::RectF((float)b.rc.left, (float)b.rc.top, (float)b.rc.right, (float)b.rc.bottom);
                const bool hov = (hoverOutline_ == static_cast<int>(i));
                uiRt_->FillRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                            hov ? hoverBr.Get() : boxBg.Get());
                uiRt_->DrawRoundedRectangle(D2D1::RoundedRect(br, 4.0f * dpi_, 4.0f * dpi_),
                                            hov ? ringBr.Get() : boxBd.Get(), 1.0f * dpi_);
                const wchar_t* cl = tr(StrId::WatermarkClear);
                ComPtr<IDWriteTextFormat> clrFmt;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                             11.5f * dpi_, L"zh-CN", &clrFmt))) {
                    clrFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    clrFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    clrFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    uiRt_->DrawTextW(cl, static_cast<UINT32>(wcslen(cl)), clrFmt.Get(), br, clrFg.Get());
                }
            }
            if (uiRt_->EndDraw() == D2DERR_RECREATE_TARGET) { discardUiRt(); }
            BitBlt(dc, 0, 0, outlineBarW_, outlineBarH_, mem, 0, 0, SRCCOPY);
            return;
        }

        if (lblFmt) {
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
                    ComPtr<ID2D1SolidColorBrush> sb = barBrushFor(colorFromRGB(seg[k]));
                    uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + offs[k].x, cy + offs[k].y), sr, sr), sb.Get());
                }
                ComPtr<ID2D1SolidColorBrush> mb = barBrushFor(colorFromRGB(curOutCol));
                uiRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.48f, r * 0.48f), mb.Get());
                bool customSel = !inOutPal(curOutCol);
                uiRt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 1.2f * dpi_, r + 1.2f * dpi_),
                                   customSel ? ringBr.Get() : dotBr.Get(),
                                   customSel ? (1.9f * dpi_) : (1.0f * dpi_));
            } else {
                ComPtr<ID2D1SolidColorBrush> cb = barBrushFor(colorFromRGB(b.rgb));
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

            ComPtr<ID2D1SolidColorBrush> railBr  = barBrushFor(D2D1::ColorF(0x475569, 0.95f));
            ComPtr<ID2D1SolidColorBrush> fillBr  = barBrushFor(D2D1::ColorF(0x22C55E, 0.98f));
            ComPtr<ID2D1SolidColorBrush> thumbBr = barBrushFor(D2D1::ColorF(0xF8FAFC, 1.0f));

            uiRt_->FillRoundedRectangle(D2D1::RoundedRect(tr, trR, trR), railBr.Get());
            D2D1_RECT_F filled = D2D1::RectF(tr.left, tr.top, std::max(tr.left + trR * 2.0f, thumbX), tr.bottom);
            uiRt_->FillRoundedRectangle(D2D1::RoundedRect(filled, trR, trR), fillBr.Get());

            bool slActive = draggingOutlineSlider_ || hoverOutlineSlider_;
            float thumbR = slActive ? (7.2f * dpi_) : (6.2f * dpi_);
            if (slActive) {
                ComPtr<ID2D1SolidColorBrush> haloBr = barBrushFor(D2D1::ColorF(0x22C55E, 0.30f));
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
        if (uiRt_->EndDraw() == D2DERR_RECREATE_TARGET) { discardUiRt(); }
    }

    BitBlt(dc, 0, 0, outlineBarW_, outlineBarH_, mem, 0, 0, SRCCOPY);
}

void PresenterSession::onMainButtonClick(int idx) {
    if (angleWaitingSecondArm_) {
        angleWaitingSecondArm_ = false;
        draftItem_ = PresItem{};
        dirty_ = true;
    }
    if (distEditing_) {
        commitDistEdit(true);
    }
    if (wmEditing_) {
        commitWmTextEdit(true);
    }
    if (textEditing_ && idx != MbBoard && idx != MbLaser && idx != MbRipple && idx != MbKeyOsd) {
        commitTextEdit(true);
    }
    if (idx != MbBoard && idx != MbLaser && idx != MbRipple && idx != MbKeyOsd) {
        selectedItem_ = -1;
        hoverItem_ = -1;
    }
    auto toggleTool = [&](Tool t) {
        laserPropActive_ = false;
        if (!clickThrough_ && tool_ == t) {
            tool_ = Tool::None;
        } else {
            clickThrough_ = false;
            tool_ = t;
        }
        applyClickThroughStyle();
    };
    switch (idx) {
    case MbPass:
        clickThrough_ = !clickThrough_;
        if (clickThrough_) laserPropActive_ = false;
        applyClickThroughStyle();
        break;
    case MbGroupShape:
        laserPropActive_ = false;
        if (!clickThrough_ && (tool_ == Tool::Rect || tool_ == Tool::Ellipse || tool_ == Tool::Triangle ||
                               tool_ == Tool::Line || tool_ == Tool::Arrow || tool_ == Tool::Distance ||
                               tool_ == Tool::Angle)) {
            tool_ = Tool::None;
        } else {
            clickThrough_ = false;
            tool_ = lastShapeTool_;
        }
        applyClickThroughStyle();
        break;
    case MbGroupBrush:
        laserPropActive_ = false;
        if (!clickThrough_ && (tool_ == Tool::Pen || tool_ == Tool::Highlighter)) {
            tool_ = Tool::None;
        } else {
            clickThrough_ = false;
            tool_ = lastBrushTool_;
        }
        applyClickThroughStyle();
        break;
    case MbGroupMask:
        laserPropActive_ = false;
        if (!clickThrough_ && (tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase)) {
            tool_ = Tool::None;
        } else {
            clickThrough_ = false;
            tool_ = lastMaskTool_;
        }
        applyClickThroughStyle();
        break;
    case MbMagnifier:
        toggleTool(Tool::Magnifier);
        break;
    case MbStep:
        toggleTool(Tool::Step);
        break;
    case MbText:
        toggleTool(Tool::Text);
        break;
    case MbWatermark:
        laserPropActive_ = false;
        if (!clickThrough_ && tool_ == Tool::Watermark) {
            tool_ = Tool::None;
        } else {
            clickThrough_ = false;
            tool_ = Tool::Watermark;
            int wi = findWatermarkItem();
            if (wi >= 0) {
                const auto& a = items_[wi];
                activeWmText_ = a.text;
                activeWmColor_ = a.colorRgb;
                activeWmFontFamily_ = a.fontFamily;
                activeWmFontSize_ = a.fontSize;
                activeWmAngle_ = a.watermarkAngle;
                activeWmOpacity_ = a.watermarkOpacity;
            } else {
                ensureWatermarkItem(true);
            }
        }
        applyClickThroughStyle();
        break;
    case MbSpotlight:
        laserPropActive_ = false;
        if (!clickThrough_ && tool_ == Tool::Spotlight) {
            tool_ = (prevTool_ == Tool::Spotlight) ? Tool::None : prevTool_;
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
        if (board_ != BoardMode::Transparent) {
            releaseDesktopSnap();
        } else if (!desktopSnapBrush_ && hasMagnifierItem()) {
            ensureDesktopSnap(true);
        }
        dirty_ = true;
        break;
    case MbLaser:
        showLaser_ = !showLaser_;
        if (showLaser_) {
            laserPropActive_ = true;
        } else {
            laserPropActive_ = false;
            laserStrokes_.clear();
        }
        layoutSubBar();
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
            wheelUndoItem_ = -2;
            if (board_ == BoardMode::Transparent && !desktopSnapBrush_ && hasMagnifierItem()) {
                ensureDesktopSnap(true);
            }
            layoutSubBar();
            dirty_ = true;
        }
        break;
    case MbRedo:
        if (!redoStack_.empty()) {
            if (undoStack_.size() >= 60) undoStack_.erase(undoStack_.begin());
            undoStack_.push_back(items_);
            items_ = std::move(redoStack_.back());
            redoStack_.pop_back();
            wheelUndoItem_ = -2;
            if (board_ == BoardMode::Transparent && !desktopSnapBrush_ && hasMagnifierItem()) {
                ensureDesktopSnap(true);
            }
            layoutSubBar();
            dirty_ = true;
        }
        break;
    case MbClear:
        if (!items_.empty()) {
            pushUndo();
            items_.clear();
        }
        if (tool_ != Tool::Magnifier) {
            releaseDesktopSnap();
        }
        laserStrokes_.clear();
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
    if (id != SubBtnId::DistCustom && distEditing_) {
        commitDistEdit(true);
    }
    if (id != SubBtnId::WatermarkText && wmEditing_) {
        commitWmTextEdit(true);
    }
    bool relayout = false;
    const bool hasSel = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()));
    const bool selIsText = hasSel && items_[selectedItem_].tool == Tool::Text;
    const bool inWm = !showingLaserProps() && !hasSel && !textEditing_ && tool_ == Tool::Watermark;

    auto applyColor = [&](uint32_t rgb) {
        if (showingLaserProps()) {
            laserColor_ = rgb;
            if (!laserStrokes_.empty()) laserStrokes_.back().colorRgb = rgb;
            return;
        }
        if (inWm) {
            activeWmColor_ = rgb;
            syncWatermarkToItems(true);
            return;
        }
        colorFor(tool_) = rgb;
        if (angleWaitingSecondArm_ && draftItem_.tool == Tool::Angle) {
            draftItem_.colorRgb = rgb;
        }
        if (hasSel && items_[selectedItem_].tool != Tool::Mosaic &&
            items_[selectedItem_].tool != Tool::Blur &&
            items_[selectedItem_].tool != Tool::SmartErase) {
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
    case SubBtnId::ToolTriangle:    tool_ = lastShapeTool_ = Tool::Triangle; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolLine:        tool_ = lastShapeTool_ = Tool::Line; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolArrow:       tool_ = lastShapeTool_ = Tool::Arrow; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolDistance:    tool_ = lastShapeTool_ = Tool::Distance; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolAngle:       tool_ = lastShapeTool_ = Tool::Angle; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolPen:         tool_ = lastBrushTool_ = Tool::Pen; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolHighlighter: tool_ = lastBrushTool_ = Tool::Highlighter; selectedItem_ = -1; relayout = true; break;
    case SubBtnId::ToolMosaic:
        tool_ = lastMaskTool_ = Tool::Mosaic;
        if (hasSel && (items_[selectedItem_].tool == Tool::Blur || items_[selectedItem_].tool == Tool::SmartErase)) {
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
        if (hasSel && (items_[selectedItem_].tool == Tool::Mosaic || items_[selectedItem_].tool == Tool::SmartErase)) {
            pushUndo();
            items_[selectedItem_].tool = Tool::Blur;
            buildMaskPatch(items_[selectedItem_]);
        } else {
            selectedItem_ = -1;
        }
        relayout = true;
        break;
    case SubBtnId::ToolSmartErase:
        tool_ = lastMaskTool_ = Tool::SmartErase;
        if (hasSel && (items_[selectedItem_].tool == Tool::Mosaic || items_[selectedItem_].tool == Tool::Blur)) {
            pushUndo();
            items_[selectedItem_].tool = Tool::SmartErase;
            buildMaskPatch(items_[selectedItem_]);
        } else {
            selectedItem_ = -1;
            maskBrushMode_ = false; // 智能橡皮擦默认矩形框选（随时可在右侧切换画笔涂抹）
        }
        relayout = true;
        break;
    case SubBtnId::MaskBrush:
        maskBrushMode_ = true;
        if (tool_ != Tool::Mosaic && tool_ != Tool::Blur && tool_ != Tool::SmartErase) tool_ = lastMaskTool_;
        selectedItem_ = -1;
        relayout = true;
        break;
    case SubBtnId::MaskRect:
        maskBrushMode_ = false;
        if (tool_ != Tool::Mosaic && tool_ != Tool::Blur && tool_ != Tool::SmartErase) tool_ = lastMaskTool_;
        selectedItem_ = -1;
        relayout = true;
        break;
    case SubBtnId::MagCircle:
        magnifierRectMode_ = false;
        if (hasSel && items_[selectedItem_].tool == Tool::Magnifier) {
            pushUndo();
            items_[selectedItem_].magnifierRect = false;
        } else {
            tool_ = Tool::Magnifier;
            selectedItem_ = -1;
        }
        relayout = true;
        break;
    case SubBtnId::MagRect:
        magnifierRectMode_ = true;
        if (hasSel && items_[selectedItem_].tool == Tool::Magnifier) {
            pushUndo();
            items_[selectedItem_].magnifierRect = true;
        } else {
            tool_ = Tool::Magnifier;
            selectedItem_ = -1;
        }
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
        std::wstring curFam = inWm ? activeWmFontFamily_
                            : (textEditing_ ? activeFontFamily_
                                            : (selIsText ? items_[selectedItem_].fontFamily : activeFontFamily_));
        std::wstring picked;
        if (pickFontFamily(curFam, menuPt, picked, hasBtnScr ? &btnScr : nullptr) && !picked.empty()) {
            if (inWm) {
                activeWmFontFamily_ = picked;
                syncWatermarkToItems(true);
            } else {
                activeFontFamily_ = picked;
                if (selIsText) {
                    pushUndo();
                    items_[selectedItem_].fontFamily = picked;
                }
                if (textEditing_) updateImePos();
            }
        }
        break;
    }
    case SubBtnId::WatermarkText:
        if (wmEditing_) {
            wmEditAnchor_ = wmEditCaret_ = wmEditBuf_.size();
            wmBlinkBase_ = GetTickCount64();
            if (canvasHwnd_) {
                SetForegroundWindow(canvasHwnd_);
                SetFocus(canvasHwnd_);
            }
            if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return;
        }
        beginWmTextEdit();
        return;
    case SubBtnId::WatermarkClear: {
        int wi = findWatermarkItem();
        if (wi >= 0) {
            pushUndo();
            items_.erase(items_.begin() + wi);
        }
        tool_ = Tool::None;
        relayout = true;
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
            uint32_t baseCol = selIsText ? items_[selectedItem_].colorRgb : colorFor(tool_);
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
        uint32_t init = showingLaserProps() ? laserColor_ : (inWm ? activeWmColor_ : (hasSel ? items_[selectedItem_].colorRgb : colorFor(tool_)));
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
    case SubBtnId::DistUnitMm:
    case SubBtnId::DistUnitCm:
    case SubBtnId::DistUnitM:
    case SubBtnId::DistUnitKm: {
        DistanceUnit u = (id == SubBtnId::DistUnitMm) ? DistanceUnit::Mm
                       : (id == SubBtnId::DistUnitCm) ? DistanceUnit::Cm
                       : (id == SubBtnId::DistUnitM)  ? DistanceUnit::M : DistanceUnit::Km;
        activeDistUnit_ = u;
        if (hasSel && items_[selectedItem_].tool == Tool::Distance) {
            pushUndo();
            items_[selectedItem_].distUnit = u;
        }
        break;
    }
    case SubBtnId::DistUnitMore: {
        const bool selIsDist = hasSel && items_[selectedItem_].tool == Tool::Distance;
        DistanceUnit curU = selIsDist ? items_[selectedItem_].distUnit : activeDistUnit_;
        POINT anchor{};
        RECT excl{};
        const RECT* pExcl = nullptr;
        if (outlineBarHwnd_) {
            RECT outScr{};
            GetWindowRect(outlineBarHwnd_, &outScr);
            for (const auto& b : outlineBtns_) {
                if (b.id == SubBtnId::DistUnitMore) {
                    anchor = POINT{ outScr.left + b.rc.left, outScr.top + b.rc.bottom + 2 };
                    excl = RECT{ outScr.left + b.rc.left, outScr.top + b.rc.top,
                                 outScr.left + b.rc.right, outScr.top + b.rc.bottom };
                    pExcl = &excl;
                    break;
                }
            }
        }
        registerSessionHotkeys(false);
        inModalDialog_ = true;
        DistanceUnit picked = curU;
        bool ok = pickDistanceMoreUnitMenu(canvasHwnd_ ? canvasHwnd_ : barHwnd_, anchor, curU, picked, pExcl);
        inModalDialog_ = false;
        if (barHwnd_ && active_) registerSessionHotkeys(true);
        if (ok) {
            activeDistUnit_ = picked;
            if (selIsDist) {
                pushUndo();
                items_[selectedItem_].distUnit = picked;
            }
        }
        break;
    }
    case SubBtnId::DistDecimals: {
        const bool selIsDist = hasSel && items_[selectedItem_].tool == Tool::Distance;
        int curD = selIsDist ? items_[selectedItem_].distDecimals : activeDistDecimals_;
        POINT anchor{};
        RECT excl{};
        const RECT* pExcl = nullptr;
        if (outlineBarHwnd_) {
            RECT outScr{};
            GetWindowRect(outlineBarHwnd_, &outScr);
            for (const auto& b : outlineBtns_) {
                if (b.id == SubBtnId::DistDecimals) {
                    anchor = POINT{ outScr.left + b.rc.left, outScr.top + b.rc.bottom + 2 };
                    excl = RECT{ outScr.left + b.rc.left, outScr.top + b.rc.top,
                                 outScr.left + b.rc.right, outScr.top + b.rc.bottom };
                    pExcl = &excl;
                    break;
                }
            }
        }
        registerSessionHotkeys(false);
        inModalDialog_ = true;
        int picked = curD;
        bool ok = pickDistanceDecimalsMenu(canvasHwnd_ ? canvasHwnd_ : barHwnd_, anchor, curD, picked, pExcl);
        inModalDialog_ = false;
        if (barHwnd_ && active_) registerSessionHotkeys(true);
        if (ok) {
            activeDistDecimals_ = picked;
            if (selIsDist) {
                pushUndo();
                items_[selectedItem_].distDecimals = picked;
            }
        }
        break;
    }
    case SubBtnId::DistCustom: {
        if (distEditing_ && distEditInBar_) {
            distEditAnchor_ = distEditCaret_ = distEditBuf_.size();
            distBlinkBase_ = GetTickCount64();
            if (canvasHwnd_) {
                SetForegroundWindow(canvasHwnd_);
                SetFocus(canvasHwnd_);
            }
            if (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
            return;
        }
        const bool selIsDist = hasSel && items_[selectedItem_].tool == Tool::Distance;
        beginDistEdit(selIsDist ? selectedItem_ : -1, true);
        return;
    }
    case SubBtnId::Angle360:
    case SubBtnId::Angle180: {
        AngleRange r = (id == SubBtnId::Angle360) ? AngleRange::Deg360 : AngleRange::Deg180;
        activeAngleRange_ = r;
        if (angleWaitingSecondArm_ && draftItem_.tool == Tool::Angle) {
            draftItem_.angleRange = r;
        }
        if (hasSel && items_[selectedItem_].tool == Tool::Angle) {
            pushUndo();
            items_[selectedItem_].angleRange = r;
        }
        break;
    }
    case SubBtnId::AngleDeg:
    case SubBtnId::AngleRad: {
        AngleUnit u = (id == SubBtnId::AngleDeg) ? AngleUnit::Degree : AngleUnit::Radian;
        activeAngleUnit_ = u;
        if (angleWaitingSecondArm_ && draftItem_.tool == Tool::Angle) {
            draftItem_.angleUnit = u;
        }
        if (hasSel && items_[selectedItem_].tool == Tool::Angle) {
            pushUndo();
            items_[selectedItem_].angleUnit = u;
        }
        break;
    }
    case SubBtnId::AngleDecimals: {
        const bool selIsAngle = hasSel && items_[selectedItem_].tool == Tool::Angle;
        int curD = selIsAngle ? items_[selectedItem_].angleDecimals : activeAngleDecimals_;
        POINT anchor{};
        RECT excl{};
        const RECT* pExcl = nullptr;
        if (outlineBarHwnd_) {
            RECT outScr{};
            GetWindowRect(outlineBarHwnd_, &outScr);
            for (const auto& b : outlineBtns_) {
                if (b.id == SubBtnId::AngleDecimals) {
                    anchor = POINT{ outScr.left + b.rc.left, outScr.top + b.rc.bottom + 2 };
                    excl = RECT{ outScr.left + b.rc.left, outScr.top + b.rc.top,
                                 outScr.left + b.rc.right, outScr.top + b.rc.bottom };
                    pExcl = &excl;
                    break;
                }
            }
        }
        registerSessionHotkeys(false);
        inModalDialog_ = true;
        int picked = curD;
        bool ok = pickDistanceDecimalsMenu(canvasHwnd_ ? canvasHwnd_ : barHwnd_, anchor, curD, picked, pExcl);
        inModalDialog_ = false;
        if (barHwnd_ && active_) registerSessionHotkeys(true);
        if (ok) {
            activeAngleDecimals_ = picked;
            if (angleWaitingSecondArm_ && draftItem_.tool == Tool::Angle) {
                draftItem_.angleDecimals = picked;
            }
            if (selIsAngle) {
                pushUndo();
                items_[selectedItem_].angleDecimals = picked;
            }
        }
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
    if (!laserStrokes_.empty()) {
        hadAnim = true;
        for (auto& st : laserStrokes_) {
            st.pts.erase(std::remove_if(st.pts.begin(), st.pts.end(),
                [now](const LaserPoint& p) { return now - p.tickMs >= 720; }), st.pts.end());
        }
        laserStrokes_.erase(std::remove_if(laserStrokes_.begin(), laserStrokes_.end(),
            [](const LaserStroke& st) { return st.pts.empty(); }), laserStrokes_.end());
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
        ULONGLONG phase = (now - textBlinkBase_) / 530;
        if (phase != lastBlinkPhase_) {
            lastBlinkPhase_ = phase;
            hadAnim = true;
        }
    }
    if (distEditing_) {
        ULONGLONG phase = (now - distBlinkBase_) / 530;
        if (phase != lastDistBlinkPhase_) {
            lastDistBlinkPhase_ = phase;
            if (distEditInBar_) {
                if (outlineBarHwnd_ && IsWindowVisible(outlineBarHwnd_)) {
                    InvalidateRect(outlineBarHwnd_, nullptr, FALSE);
                }
            } else {
                hadAnim = true;
            }
        }
    }
    if (wmEditing_) {
        ULONGLONG phase = (now - wmBlinkBase_) / 530;
        if (phase != lastWmBlinkPhase_) {
            lastWmBlinkPhase_ = phase;
            if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) {
                InvalidateRect(subBarHwnd_, nullptr, FALSE);
            }
        }
    }

    if (dirty_ || hadAnim) renderCanvas();
}

void PresenterSession::pushLaserPoint(POINT screenPt) {
    if (!active_ || !showLaser_ || inModalDialog_) return;
    // 拖动工具条、悬停在工具条上、或在非穿透画布里拖拽标注时暂不叠加激光尾迹
    if (draggingBar_ || draggingSlider_ || draggingOutlineSlider_ || draggingWmAngle_ || draggingWmOpacity_ || isPointOnBars(screenPt)) return;
    if (!clickThrough_ && (drawing_ || movingItem_ || resizingTextItem_ || rotatingTextItem_ || resizingItem_ || textSelecting_ || textDraggingBox_ || textResizingBox_ || distEditing_ || wmEditing_ || angleWaitingSecondArm_ || angleDragHandle_ >= 0 || distDragHandle_ >= 0 || cornerDragIdx_ >= 0 || triAnchorIdx_ >= 0 || triSegIdx_ >= 0 || dragArrowHandle_ >= 0)) return;

    const ULONGLONG nowMs = GetTickCount64();
    const D2D1_POINT_2F pt{
        static_cast<float>(screenPt.x - virtualBounds_.left),
        static_cast<float>(screenPt.y - virtualBounds_.top)
    };

    bool startNew = laserStrokes_.empty() || laserStrokes_.back().pts.empty();
    if (!startNew) {
        const auto& last = laserStrokes_.back().pts.back();
        const float dist = std::hypot(pt.x - last.pt.x, pt.y - last.pt.y);
        if (dist < 1.5f * dpi_) return;
        if (nowMs - last.tickMs > 180 || dist > 260.0f * dpi_) {
            startNew = true;
        }
    }

    if (startNew) {
        LaserStroke ls;
        ls.colorRgb = laserColor_;
        ls.width = laserWidth_;
        ls.pts.push_back(LaserPoint{ pt, nowMs });
        laserStrokes_.push_back(std::move(ls));
        if (laserStrokes_.size() > 12) laserStrokes_.erase(laserStrokes_.begin());
    } else {
        auto& pts = laserStrokes_.back().pts;
        pts.push_back(LaserPoint{ pt, nowMs });
        if (pts.size() > 260) pts.erase(pts.begin());
    }
    dirty_ = true;
    if (barHwnd_ && !laserRenderPending_) {
        laserRenderPending_ = true;
        PostMessageW(barHwnd_, WM_APP_LASER_UPDATE, 0, 0);
    }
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
    if (!active_ || !showKeyOsd_ || textEditing_ || wmEditing_) return;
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
        if (gActivePresenter->passHookActive_ && gActivePresenter->passHotkey_.hasMouse() && gActivePresenter->barHwnd_) {
            bool block = false;
            int hit = gActivePresenter->passMatcher_.onMouseEvent(wp, &gActivePresenter->passHotkey_, 1, block);
            if (hit == 0) {
                PostMessageW(gActivePresenter->barHwnd_, WM_HOTKEY, kHkPresPass, 0);
            }
            if (block) return 1;
        }
        if (wp == WM_MOUSEMOVE) {
            if (gActivePresenter->showLaser_) {
                const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
                gActivePresenter->pushLaserPoint(ms->pt);
            }
        } else if (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lp);
            gActivePresenter->pushRipple(ms->pt, wp == WM_RBUTTONDOWN);
            // 穿透模式下点击底层桌面窗口时，自动收起激光笔调色条，避免遮挡演示内容
            if (wp == WM_LBUTTONDOWN && gActivePresenter->clickThrough_ && gActivePresenter->laserPropActive_ &&
                !gActivePresenter->inModalDialog_ && !gActivePresenter->isPointOnBars(ms->pt) && gActivePresenter->barHwnd_) {
                PostMessageW(gActivePresenter->barHwnd_, WM_APP_HIDE_LASER_PROP, 0, 0);
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

LRESULT CALLBACK PresenterSession::keyHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gActivePresenter && gActivePresenter->active_) {
        const auto* ks = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if (gActivePresenter->passHookActive_ && gActivePresenter->barHwnd_) {
            bool block = false;
            int hit = gActivePresenter->passMatcher_.onKeyEvent(wp, ks->vkCode, &gActivePresenter->passHotkey_, 1, block);
            if (hit == 0) {
                PostMessageW(gActivePresenter->barHwnd_, WM_HOTKEY, kHkPresPass, 0);
            }
            if (block) return 1;
        }
        if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN) {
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
            if (distEditing_ && !distEditInBar_ && distEditIdx_ >= 0 &&
                distEditIdx_ < static_cast<int>(items_.size()) &&
                items_[distEditIdx_].tool == Tool::Distance) {
                const auto& it = items_[distEditIdx_];
                const float sw = it.width * dpi_;
                std::wstring lbl = distEditBuf_ + L" " + distanceUnitLabel(it.distUnit);
                D2D1_RECT_F rc = AnnotationDocument::distanceLabelRect(it.start, it.end, sw, lbl, dpi_);
                if (distEditSelecting_ || (lpPt.x >= rc.left && lpPt.x <= rc.right && lpPt.y >= rc.top && lpPt.y <= rc.bottom)) {
                    SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                    return TRUE;
                }
            }
            if (textEditing_) {
                D2D1_RECT_F tb{}, outer{};
                measureActiveTextBounds(tb, outer);
                // 旋转编辑态：把鼠标世界点逆旋转回文字局部坐标系再命中框 / 缩放手柄
                D2D1_POINT_2F q = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(lpPt.x), static_cast<float>(lpPt.y)));
                if (textResizingBox_ || std::hypot(q.x - outer.right, q.y - outer.bottom) <= 10.0f * dpi_) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                    return TRUE;
                }
                bool inTb = (q.x >= tb.left && q.x <= tb.right && q.y >= tb.top && q.y <= tb.bottom);
                bool inOuter = (q.x >= outer.left && q.x <= outer.right && q.y >= outer.top && q.y <= outer.bottom);
                if (textDraggingBox_ || (inOuter && !inTb)) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return TRUE;
                }
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                items_[selectedItem_].tool == Tool::Angle) {
                const auto& a = items_[selectedItem_];
                const D2D1_POINT_2F arcH = angleArcHandlePos(a.start, a.end, a.angleEnd,
                                                               a.angleRange, dpi_, a.angleArcR);
                for (D2D1_POINT_2F hp : { a.start, a.end, a.angleEnd, arcH }) {
                    if (std::hypot(lpPt.x - hp.x, lpPt.y - hp.y) <= 10.0f * dpi_) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                }
            }
            // 测量：起终点两个端点手柄，命中给手型（无中间点、无整体缩放）
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                items_[selectedItem_].tool == Tool::Distance) {
                const auto& a = items_[selectedItem_];
                for (D2D1_POINT_2F hp : { a.start, a.end }) {
                    if (std::hypot(lpPt.x - hp.x, lpPt.y - hp.y) <= 10.0f * dpi_) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                }
            }
            // 三角形：所有顶点 + 每段中点拖出柄（含闭合边），命中给手型
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                items_[selectedItem_].tool == Tool::Triangle) {
                const auto& a = items_[selectedItem_];
                const auto v = triangleVertices(a.start, a.end, a.pts);
                for (const auto& hp : v)
                    if (std::hypot(lpPt.x - hp.x, lpPt.y - hp.y) <= 10.0f * dpi_) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
                    }
                for (const auto& hp : polygonMidHandles(v))
                    if (std::hypot(lpPt.x - hp.x, lpPt.y - hp.y) <= 10.0f * dpi_) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
                    }
            }
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                items_[selectedItem_].tool == Tool::Arrow) {
                const auto& a = items_[selectedItem_];
                const D2D1_POINT_2F m = arrowMidPoint(a.start, a.end, a.arrowMid, a.arrowKind);
                for (D2D1_POINT_2F hp : { a.start, a.end, m }) {
                    if (std::hypot(lpPt.x - hp.x, lpPt.y - hp.y) <= 10.0f * dpi_) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                }
            }
            // 直线：所有锚点 + 每段中点拖出柄，命中给手型（与按下判定同一套几何）
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                items_[selectedItem_].tool == Tool::Line) {
                const auto& a = items_[selectedItem_];
                const auto anchors = lineAnchorPoints(a.start, a.end, a.pts);
                const auto handles = lineMidHandles(anchors, a.arrowKind == ArrowKind::Curved);
                for (const auto& hp : anchors)
                    if (std::hypot(lpPt.x - hp.x, lpPt.y - hp.y) <= 10.0f * dpi_) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
                    }
                for (const auto& hp : handles)
                    if (std::hypot(lpPt.x - hp.x, lpPt.y - hp.y) <= 10.0f * dpi_) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
                    }
            }
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                isRotatableToolOrdinal(static_cast<int>(items_[selectedItem_].tool))) {
                const auto& a = items_[selectedItem_];
                const D2D1_RECT_F lr = rotatableLocalRect(a, 4.0f * dpi_,
                                                          a.tool == Tool::Text, textSizeOf(a));
                // 顶部旋转手柄：鼠标移上去给手型，与按下命中用同一套通用几何
                D2D1_POINT_2F hp = rotateHandlePos(lr, a.textAngle, 18.0f * dpi_);
                if (std::hypot(lpPt.x - hp.x, lpPt.y - hp.y) <= 10.0f * dpi_) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
                // 右下缩放手柄：旋转后角点（与按下命中一致，不再用 AABB 右下角）
                D2D1_POINT_2F corner = rotatedCorner(lr, a.textAngle);
                if (std::hypot(lpPt.x - corner.x, lpPt.y - corner.y) <= 10.0f * dpi_) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                    return TRUE;
                }
                // 方形：四角内部圆角柄，鼠标移上去给手型
                if (a.tool == Tool::Rect) {
                    for (const auto& hp2 : cornerHandlePositions(makeNormRectF(a.start, a.end),
                                                                 24.0f * dpi_, a.cornerRadii, a.textAngle)) {
                        if (std::hypot(lpPt.x - hp2.x, lpPt.y - hp2.y) <= 10.0f * dpi_) {
                            SetCursor(LoadCursorW(nullptr, IDC_HAND));
                            return TRUE;
                        }
                    }
                }
            }
            // 右下角整体缩放圆点：序号/放大镜/遮挡/画笔/角度 选中后命中给斜向缩放光标
            // 矩形/椭圆（可旋转）已在上方用 rotatedCorner 处理，这里排除以免用 AABB 角点误命中
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                hasCornerResizeOrdinal(static_cast<int>(items_[selectedItem_].tool)) &&
                !isRotatableToolOrdinal(static_cast<int>(items_[selectedItem_].tool))) {
                const auto& sel = items_[selectedItem_];
                D2D1_RECT_F bb = boundsOfItem(sel);
                D2D1_POINT_2F hdl = cornerResizeHandlePos(bb, D2D1::Point2F(), 4.0f * dpi_);
                if (std::hypot(lpPt.x - hdl.x, lpPt.y - hdl.y) <= 10.0f * dpi_) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                    return TRUE;
                }
            }
            if (movingItem_) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return TRUE;
            }
            if (tool_ != Tool::Spotlight && hoverItem_ >= 0) {
                SetCursor(LoadCursorW(nullptr, hoverItem_ == selectedItem_ ? IDC_SIZEALL : IDC_HAND));
                return TRUE;
            }
            if (tool_ == Tool::Text) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            SetCursor(LoadCursorW(nullptr, (tool_ == Tool::None || tool_ == Tool::Watermark) ? IDC_ARROW : IDC_CROSS));
            return TRUE;
        }
        break;

    case WM_IME_STARTCOMPOSITION:
        if (wmEditing_) updateWmImePos();
        else updateImePos();
        break;

    case WM_IME_COMPOSITION:
        if (wmEditing_) {
            if (lp & GCS_COMPSTR) {
                if (HIMC himc = ImmGetContext(hwnd)) {
                    LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                    if (bytes > 0) {
                        wmImeComp_.resize(static_cast<size_t>(bytes) / sizeof(wchar_t));
                        ImmGetCompositionStringW(himc, GCS_COMPSTR, wmImeComp_.data(), static_cast<DWORD>(bytes));
                    } else {
                        wmImeComp_.clear();
                    }
                    ImmReleaseContext(hwnd, himc);
                }
                if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            }
            if (lp & GCS_RESULTSTR) {
                wmImeComp_.clear();
            }
        }
        break;

    case WM_IME_ENDCOMPOSITION:
        if (wmEditing_) {
            wmImeComp_.clear();
            if (subBarHwnd_ && IsWindowVisible(subBarHwnd_)) InvalidateRect(subBarHwnd_, nullptr, FALSE);
        }
        break;

    case WM_LBUTTONDBLCLK: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (distEditing_ && !distEditInBar_ && distEditIdx_ >= 0 &&
            distEditIdx_ < static_cast<int>(items_.size()) &&
            items_[distEditIdx_].tool == Tool::Distance) {
            const auto& it = items_[distEditIdx_];
            const float sw = it.width * dpi_;
            std::wstring lbl = distEditBuf_ + L" " + distanceUnitLabel(it.distUnit);
            D2D1_RECT_F rc = AnnotationDocument::distanceLabelRect(it.start, it.end, sw, lbl, dpi_);
            if (pt.x >= rc.left && pt.x <= rc.right && pt.y >= rc.top && pt.y <= rc.bottom) {
                distEditAnchor_ = 0;
                distEditCaret_ = distEditBuf_.size();
                distBlinkBase_ = GetTickCount64();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
        }
        if (textEditing_) {
            D2D1_RECT_F tb{}, outer{};
            measureActiveTextBounds(tb, outer);
            // 框判定用局部点；hitTestActiveTextPos 内部已自带逆旋转，仍传世界点
            D2D1_POINT_2F q = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)));
            if (q.x >= tb.left && q.x <= tb.right && q.y >= tb.top && q.y <= tb.bottom) {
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
        int hitAny = hitTestItem(pt);
        if (hitAny >= 0 && items_[hitAny].tool == Tool::Distance) {
            beginDistEdit(hitAny, false);
            return 0;
        }
        return 0;
    }

    case WM_RBUTTONUP:
        if (angleWaitingSecondArm_) {
            angleWaitingSecondArm_ = false;
            draftItem_ = PresItem{};
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (wmEditing_) {
            commitWmTextEdit(true);
            return 0;
        }
        if (distEditing_) {
            commitDistEdit(true);
            return 0;
        }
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
        if (wmEditing_) {
            commitWmTextEdit(true);
            return 0;
        }
        if (distEditing_) {
            if (!distEditInBar_ && distEditIdx_ >= 0 && distEditIdx_ < static_cast<int>(items_.size()) &&
                items_[distEditIdx_].tool == Tool::Distance) {
                const auto& it = items_[distEditIdx_];
                const float sw = it.width * dpi_;
                std::wstring lbl = distEditBuf_ + L" " + distanceUnitLabel(it.distUnit);
                D2D1_RECT_F rc = AnnotationDocument::distanceLabelRect(it.start, it.end, sw, lbl, dpi_);
                if (pt.x >= rc.left && pt.x <= rc.right && pt.y >= rc.top && pt.y <= rc.bottom) {
                    size_t pos = AnnotationDocument::hitTestDistanceInlineCaret(
                        it.start, it.end, sw, it.distUnit, distEditBuf_,
                        D2D1::Point2F((float)pt.x, (float)pt.y), dpi_);
                    distEditCaret_ = pos;
                    if (!(GetKeyState(VK_SHIFT) & 0x8000)) {
                        distEditAnchor_ = pos;
                    }
                    distEditSelecting_ = true;
                    SetCapture(hwnd);
                    distBlinkBase_ = GetTickCount64();
                    dirty_ = true;
                    renderCanvas();
                    return 0;
                }
            }
            commitDistEdit(true);
            return 0;
        }
        if (textEditing_) {
            D2D1_RECT_F tb{}, outer{};
            measureActiveTextBounds(tb, outer);
            // 框 / 手柄判定用局部点；hitTestActiveTextPos 内部已自带逆旋转，仍传世界点
            D2D1_POINT_2F q = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)));
            if (std::hypot(q.x - outer.right, q.y - outer.bottom) <= 10.0f * dpi_) {
                textResizingBox_ = true;
                resizeStartFontSize_ = activeFontSize_;
                resizeStartBaseH_ = std::max(16.0f * dpi_, outer.bottom - textPos_.y);
                SetCapture(hwnd);
                return 0;
            }
            bool inTb = (q.x >= tb.left && q.x <= tb.right && q.y >= tb.top && q.y <= tb.bottom);
            bool inOuter = (q.x >= outer.left && q.x <= outer.right && q.y >= outer.top && q.y <= outer.bottom);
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

        // 角度两步绘制第 2 步：单击确定第二条边完成绘制
        if (angleWaitingSecondArm_ && draftItem_.tool == Tool::Angle) {
            float ex = static_cast<float>(pt.x);
            float ey = static_cast<float>(pt.y);
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                float ddx = ex - draftItem_.start.x;
                float ddy = ey - draftItem_.start.y;
                float len = std::hypot(ddx, ddy);
                if (len > 1.0f) {
                    constexpr float kPi12 = 0.2617993878f;
                    float baseA = std::atan2(draftItem_.end.y - draftItem_.start.y, draftItem_.end.x - draftItem_.start.x);
                    float snapped = baseA + std::round((std::atan2(ddy, ddx) - baseA) / kPi12) * kPi12;
                    ex = draftItem_.start.x + std::cos(snapped) * len;
                    ey = draftItem_.start.y + std::sin(snapped) * len;
                }
            }
            draftItem_.angleEnd = D2D1::Point2F(ex, ey);
            if (std::hypot(draftItem_.angleEnd.x - draftItem_.start.x, draftItem_.angleEnd.y - draftItem_.start.y) >= 4.0f) {
                pushUndo();
                items_.push_back(std::move(draftItem_));
            }
            angleWaitingSecondArm_ = false;
            draftItem_ = PresItem{};
            selectedItem_ = -1;
            hoverItem_ = -1;
            layoutSubBar();
            dirty_ = true;
            renderCanvas();
            if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
            return 0;
        }

        // 检测是否点中已选中角度图元的 3 个端点手柄 + 弧中点半径手柄（端点优先）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Angle) {
            const auto& a = items_[selectedItem_];
            D2D1_POINT_2F pts[4] = { a.start, a.end, a.angleEnd,
                angleArcHandlePos(a.start, a.end, a.angleEnd, a.angleRange, dpi_, a.angleArcR) };
            for (int k = 0; k < 4; ++k) {
                if (std::hypot(pt.x - pts[k].x, pt.y - pts[k].y) <= 10.0f * dpi_) {
                    angleDragHandle_ = k;
                    itemDragUndoPushed_ = false;
                    SetCapture(hwnd);
                    return 0;
                }
            }
        }

        // 测量：命中起/终端点手柄 → 拖动改距离（无中间点、无整体缩放）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Distance) {
            const auto& a = items_[selectedItem_];
            D2D1_POINT_2F pts[2] = { a.start, a.end };
            for (int k = 0; k < 2; ++k) {
                if (std::hypot(pt.x - pts[k].x, pt.y - pts[k].y) <= 10.0f * dpi_) {
                    distDragHandle_ = k;
                    itemDragUndoPushed_ = false;
                    SetCapture(hwnd);
                    return 0;
                }
            }
        }

        // 三角形：命中已有顶点 → 拖动改位置；命中段中点柄 → 拖一次新增一个顶点（顶点优先）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Triangle) {
            const auto& a = items_[selectedItem_];
            const auto v = triangleVertices(a.start, a.end, a.pts);
            for (size_t k = 0; k < v.size(); ++k) {
                if (std::hypot(pt.x - v[k].x, pt.y - v[k].y) <= 10.0f * dpi_) {
                    triAnchorIdx_ = static_cast<int>(k);
                    triSegIdx_ = -1;
                    itemDragUndoPushed_ = false;
                    SetCapture(hwnd);
                    return 0;
                }
            }
            const auto handles = polygonMidHandles(v);
            for (size_t k = 0; k < handles.size(); ++k) {
                if (std::hypot(pt.x - handles[k].x, pt.y - handles[k].y) <= 10.0f * dpi_) {
                    triSegIdx_ = static_cast<int>(k);
                    triAnchorIdx_ = -1;
                    triSegPendingAdd_ = true;
                    itemDragUndoPushed_ = false;
                    SetCapture(hwnd);
                    return 0;
                }
            }
        }

        // 直线：命中已有锚点 → 拖动改位置；命中段中点柄 → 拖一次新增一个锚点（锚点优先）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Line) {
            const auto& a = items_[selectedItem_];
            const auto anchors = lineAnchorPoints(a.start, a.end, a.pts);
            for (size_t k = 0; k < anchors.size(); ++k) {
                if (std::hypot(pt.x - anchors[k].x, pt.y - anchors[k].y) <= 10.0f * dpi_) {
                    lineAnchorIdx_ = static_cast<int>(k);
                    lineSegIdx_ = -1;
                    dragArrowHandle_ = -1;
                    itemDragUndoPushed_ = false;
                    SetCapture(hwnd);
                    return 0;
                }
            }
            const auto handles = lineMidHandles(anchors, a.arrowKind == ArrowKind::Curved);
            for (size_t k = 0; k < handles.size(); ++k) {
                if (std::hypot(pt.x - handles[k].x, pt.y - handles[k].y) <= 10.0f * dpi_) {
                    lineSegIdx_ = static_cast<int>(k);
                    lineAnchorIdx_ = -1;
                    lineSegPendingAdd_ = true;
                    dragArrowHandle_ = -1;
                    itemDragUndoPushed_ = false;
                    SetCapture(hwnd);
                    return 0;
                }
            }
        }

        // 检测是否点中已选中箭头图元的头 / 中 / 尾三个控制点
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Arrow) {
            const auto& a = items_[selectedItem_];
            const D2D1_POINT_2F m = arrowMidPoint(a.start, a.end, a.arrowMid, a.arrowKind);
            int hit = -1;
            if (std::hypot(pt.x - a.end.x, pt.y - a.end.y) <= 10.0f * dpi_) hit = 0;
            else if (std::hypot(pt.x - a.start.x, pt.y - a.start.y) <= 10.0f * dpi_) hit = 1;
            else if (std::hypot(pt.x - m.x, pt.y - m.y) <= 10.0f * dpi_) hit = 2;
            if (hit >= 0) {
                dragArrowHandle_ = hit;
                itemDragUndoPushed_ = false;
                SetCapture(hwnd);
                return 0;
            }
        }

        // 可旋转标注（文字 / 矩形 / 椭圆）的选中手柄：四角圆角柄 > 顶部旋转手柄 > 右下缩放手柄
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            isRotatableToolOrdinal(static_cast<int>(items_[selectedItem_].tool))) {
            const auto& a = items_[selectedItem_];
            const D2D1_RECT_F lr = rotatableLocalRect(a, 4.0f * dpi_,
                                                      a.tool == Tool::Text, textSizeOf(a));
            const D2D1_POINT_2F c = rectCenterF(lr);
            const D2D1_RECT_F baseRc = (a.tool == Tool::Text) ? lr : makeNormRectF(a.start, a.end);
            // 方形：四角内部控制点（优先，避免与右下缩放圆点抢命中）
            if (a.tool == Tool::Rect) {
                const auto handles = cornerHandlePositions(baseRc, 24.0f * dpi_, a.cornerRadii, a.textAngle);
                for (int k = 0; k < 4; ++k) {
                    if (std::hypot(pt.x - handles[k].x, pt.y - handles[k].y) <= 10.0f * dpi_) {
                        cornerDragIdx_ = k;
                        cornerDragShift_ = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                        cornerDragStartR_ = a.cornerRadii;
                        cornerDragStartProj_ = cornerRadiusProjection(
                            baseRc, k,
                            toLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)),
                                         rectCenterF(baseRc), a.textAngle));
                        itemDragUndoPushed_ = false;
                        SetCapture(hwnd);
                        return 0;
                    }
                }
            }
            // 顶部旋转手柄（拖拽绕局部矩形中心旋转）
            D2D1_POINT_2F hp = rotateHandlePos(lr, a.textAngle, 18.0f * dpi_);
            if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi_) {
                rotateLastPointer_ = static_cast<float>(std::atan2(pt.y - c.y, pt.x - c.x) * 180.0 / 3.14159265358979323846);
                itemDragUndoPushed_ = false;
                rotatingTextItem_ = true;
                SetCapture(hwnd);
                return 0;
            }
            // 矩形 / 椭圆：旋转后的右下角 → 几何整体缩放（文字走下面的字号缩放专用分支）
            if (a.tool != Tool::Text) {
                D2D1_POINT_2F corner = rotatedCorner(lr, a.textAngle);
                if (std::hypot(pt.x - corner.x, pt.y - corner.y) <= 10.0f * dpi_) {
                    resizeItemSnapshot_ = a;
                    resizeItemCenter_ = rectCenterF(baseRc);
                    resizeItemBaseDist_ = std::max(1.0f, std::hypot(corner.x - resizeItemCenter_.x,
                                                                     corner.y - resizeItemCenter_.y));
                    itemDragUndoPushed_ = false;
                    resizingItem_ = true;
                    SetCapture(hwnd);
                    return 0;
                }
            }
        }

        // 检测是否点中已选中文字图元的右下角缩放圆点手柄（直接拖拽调字号）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Text) {
            const auto& a = items_[selectedItem_];
            auto sz = textSizeOf(a);
            float pad = 4.0f * dpi_;
            D2D1_RECT_F lr = D2D1::RectF(a.start.x - pad, a.start.y - pad,
                                         a.start.x + sz.width + pad, a.start.y + sz.height + pad);
            D2D1_POINT_2F c{ (lr.left + lr.right) * 0.5f, (lr.top + lr.bottom) * 0.5f };
            D2D1_POINT_2F corner = rotateAroundPoint(D2D1::Point2F(lr.right, lr.bottom), c, a.textAngle);
            if (std::hypot(pt.x - corner.x, pt.y - corner.y) <= 10.0f * dpi_) {
                resizeStartFontSize_ = a.fontSize;
                resizeStartBaseH_ = std::max(16.0f * dpi_, lr.bottom - a.start.y);
                itemDragUndoPushed_ = false;
                resizingTextItem_ = true;
                SetCapture(hwnd);
                return 0;
            }
        }

        // 右下角整体缩放圆点：按下存快照 + 固定中心 + 初始距，拖拽时按累计 factor 从快照重算
        // 矩形/椭圆（可旋转）已在上方用 rotatedCorner 命中，这里排除以免重复命中
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            hasCornerResizeOrdinal(static_cast<int>(items_[selectedItem_].tool)) &&
            !isRotatableToolOrdinal(static_cast<int>(items_[selectedItem_].tool))) {
            const auto& sel = items_[selectedItem_];
            D2D1_RECT_F bb = boundsOfItem(sel);
            D2D1_POINT_2F c = rectCenterF(bb);
            D2D1_POINT_2F hdl = cornerResizeHandlePos(bb, D2D1::Point2F(), 4.0f * dpi_);
            if (std::hypot(pt.x - hdl.x, pt.y - hdl.y) <= 10.0f * dpi_) {
                resizeItemSnapshot_ = sel;
                resizeItemCenter_ = c;
                resizeItemBaseDist_ = std::max(1.0f, std::hypot(hdl.x - c.x, hdl.y - c.y));
                itemDragUndoPushed_ = false;
                resizingItem_ = true;
                SetCapture(hwnd);
                return 0;
            }
        }

        // 非聚光灯/非涂抹打码模式下：已选中图元直接拖动；未选中图元进入待判定（单击才选中出蓝框，直接拖拽则按当前工具新建标注）
        const bool paintingMaskNow = (tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) && maskBrushMode_;
        if (!paintingMaskNow && tool_ != Tool::Spotlight) {
            int hit = hitTestItem(pt);
            if (hit >= 0) {
                if (hit == selectedItem_) {
                    if (items_[hit].tool == Tool::Magnifier || items_[hit].tool == Tool::Mosaic ||
                        items_[hit].tool == Tool::Blur || items_[hit].tool == Tool::SmartErase) {
                        ensureDesktopSnap(items_[hit].tool == Tool::Magnifier);
                    }
                    itemDragLast_ = pt;
                    itemDragUndoPushed_ = false;
                    movingItem_ = true;
                    SetCapture(hwnd);
                    dirty_ = true;
                    renderCanvas();
                    return 0;
                }
                pendingSelect_ = true;
                pendingSelectIdx_ = hit;
                pendingPressPt_ = pt;
                SetCapture(hwnd);
                return 0;
            }
        }

        if (selectedItem_ >= 0 || laserPropActive_) {
            selectedItem_ = -1;
            laserPropActive_ = false;
            layoutSubBar();
            dirty_ = true;
            renderCanvas();
        }

        if (tool_ == Tool::Text) {
            beginTextEdit(pt, -1);
            return 0;
        }
        if (tool_ == Tool::Step) {
            pushUndo();
            PresItem st;
            st.tool = Tool::Step;
            st.colorRgb = colorFor(tool_);
            st.width = strokeWFor(tool_);
            st.stepNumber = nextStepNumber();
            st.start = D2D1::Point2F((float)pt.x, (float)pt.y);
            st.end = st.start;
            items_.push_back(std::move(st));
            selectedItem_ = -1;
            hoverItem_ = -1;
            layoutSubBar();
            dirty_ = true;
            renderCanvas();
            if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
            return 0;
        }
        if (tool_ != Tool::None && tool_ != Tool::Spotlight && tool_ != Tool::Watermark) {
            if (tool_ == Tool::Magnifier || tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) {
                ensureDesktopSnap(tool_ == Tool::Magnifier);
            }
            drawing_ = true;
            shiftLineActive_ = false;
            shiftAnchorIdx_ = 0;
            draftItem_ = PresItem{};
            draftItem_.tool = tool_;
            draftItem_.colorRgb = colorFor(tool_);
            draftItem_.width = strokeWFor(tool_);
            draftItem_.maskStrength = std::min(strokeWFor(tool_), kMaxMaskStrength);
            draftItem_.zoom = activeZoom_;
            draftItem_.magnifierRect = magnifierRectMode_;
            draftItem_.distUnit = activeDistUnit_;
            draftItem_.distDecimals = activeDistDecimals_;
            draftItem_.distHasCustom = activeDistHasCustom_;
            draftItem_.distCustomValue = activeDistCustomVal_;
            draftItem_.angleRange = activeAngleRange_;
            draftItem_.angleUnit = activeAngleUnit_;
            draftItem_.angleDecimals = activeAngleDecimals_;
            draftItem_.start = D2D1::Point2F((float)pt.x, (float)pt.y);
            draftItem_.end = draftItem_.start;
            draftItem_.angleEnd = draftItem_.start;
            if (tool_ == Tool::Pen || tool_ == Tool::Highlighter ||
                ((tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) && maskBrushMode_)) {
                draftItem_.pts.push_back(draftItem_.start);
                if (tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                    buildMaskPatch(draftItem_);
                }
            }
            SetCapture(hwnd);
            dirty_ = true;
            if (tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) {
                renderCanvas();
            }
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        cursorLocal_ = pt;
        if (textResizingBox_ && textEditing_) {
            // 缩放按文字局部坐标的垂直距离算，旋转态下先逆旋转鼠标点
            D2D1_POINT_2F localPt = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)));
            float curH = std::max(12.0f * dpi_, localPt.y - textPos_.y);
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
        if (distEditSelecting_ && distEditing_ && !distEditInBar_ && distEditIdx_ >= 0 &&
            distEditIdx_ < static_cast<int>(items_.size()) &&
            items_[distEditIdx_].tool == Tool::Distance) {
            const auto& it = items_[distEditIdx_];
            const float sw = it.width * dpi_;
            size_t np = AnnotationDocument::hitTestDistanceInlineCaret(
                it.start, it.end, sw, it.distUnit, distEditBuf_,
                D2D1::Point2F((float)pt.x, (float)pt.y), dpi_);
            if (np != distEditCaret_) {
                distEditCaret_ = np;
                distBlinkBase_ = GetTickCount64();
                dirty_ = true;
                renderCanvas();
            }
            return 0;
        }
        if (angleDragHandle_ >= 0 && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Angle) {
            auto& a = items_[selectedItem_];
            if (!itemDragUndoPushed_) {
                pushUndo();
                itemDragUndoPushed_ = true;
            }
            float ex = static_cast<float>(pt.x);
            float ey = static_cast<float>(pt.y);
            if (angleDragHandle_ == 3) {
                // 弧中点半径拖柄：只改弧半径，不动两条边与角度数值；上限为较短边，弧端点不得越界
                const float maxR = angleArcMaxRadius(a.start, a.end, a.angleEnd);
                a.angleArcR = std::clamp(std::hypot(ex - a.start.x, ey - a.start.y),
                                         std::min(12.0f, maxR), maxR);
            } else if ((GetKeyState(VK_SHIFT) & 0x8000) && (angleDragHandle_ == 1 || angleDragHandle_ == 2)) {
                float ddx = ex - a.start.x;
                float ddy = ey - a.start.y;
                float len = std::hypot(ddx, ddy);
                if (len > 1.0f) {
                    constexpr float kPi12 = 0.2617993878f;
                    D2D1_POINT_2F refArm = (angleDragHandle_ == 1) ? a.angleEnd : a.end;
                    float baseA = std::atan2(refArm.y - a.start.y, refArm.x - a.start.x);
                    float snapped = baseA + std::round((std::atan2(ddy, ddx) - baseA) / kPi12) * kPi12;
                    ex = a.start.x + std::cos(snapped) * len;
                    ey = a.start.y + std::sin(snapped) * len;
                }
            }
            if (angleDragHandle_ == 0) a.start = D2D1::Point2F(ex, ey);
            else if (angleDragHandle_ == 1) a.end = D2D1::Point2F(ex, ey);
            else if (angleDragHandle_ == 2) a.angleEnd = D2D1::Point2F(ex, ey);
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (distDragHandle_ >= 0 && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Distance) {
            auto& a = items_[selectedItem_];
            if (!itemDragUndoPushed_) {
                pushUndo();
                itemDragUndoPushed_ = true;
            }
            const D2D1_POINT_2F cur = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y));
            if (distDragHandle_ == 0) a.start = cur;
            else a.end = cur;
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if ((triAnchorIdx_ >= 0 || triSegIdx_ >= 0) && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Triangle) {
            auto& a = items_[selectedItem_];
            if (!itemDragUndoPushed_) {
                pushUndo();
                itemDragUndoPushed_ = true;
            }
            const D2D1_POINT_2F cur = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y));
            // 首次操作先把派生 3 顶点固化进 pts，之后形状完全由顶点序列决定
            if (a.pts.empty()) a.pts = triangleVertices(a.start, a.end, a.pts);
            if (triSegIdx_ >= 0) {
                if (triSegPendingAdd_) {
                    a.pts.insert(a.pts.begin() + triSegIdx_ + 1, cur);
                    triSegPendingAdd_ = false;
                    triAnchorIdx_ = triSegIdx_ + 1; // 后续持续更新这个新顶点
                } else if (triAnchorIdx_ >= 0 && triAnchorIdx_ < static_cast<int>(a.pts.size())) {
                    a.pts[triAnchorIdx_] = cur;
                }
            } else if (triAnchorIdx_ >= 0 && triAnchorIdx_ < static_cast<int>(a.pts.size())) {
                a.pts[triAnchorIdx_] = cur;
            }
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (angleWaitingSecondArm_ && draftItem_.tool == Tool::Angle) {
            float ex = static_cast<float>(pt.x);
            float ey = static_cast<float>(pt.y);
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                float ddx = ex - draftItem_.start.x;
                float ddy = ey - draftItem_.start.y;
                float len = std::hypot(ddx, ddy);
                if (len > 1.0f) {
                    constexpr float kPi12 = 0.2617993878f;
                    float baseA = std::atan2(draftItem_.end.y - draftItem_.start.y, draftItem_.end.x - draftItem_.start.x);
                    float snapped = baseA + std::round((std::atan2(ddy, ddx) - baseA) / kPi12) * kPi12;
                    ex = draftItem_.start.x + std::cos(snapped) * len;
                    ey = draftItem_.start.y + std::sin(snapped) * len;
                }
            }
            draftItem_.angleEnd = D2D1::Point2F(ex, ey);
            dirty_ = true;
            renderCanvas();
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
        if ((lineAnchorIdx_ >= 0 || lineSegIdx_ >= 0) &&
            selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Line) {
            auto& a = items_[selectedItem_];
            if (!itemDragUndoPushed_) { pushUndo(); itemDragUndoPushed_ = true; }
            const D2D1_POINT_2F cur = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y));
            const bool fine = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (lineSegIdx_ >= 0) {
                // 首次移动把新锚点插到该段中间，之后持续更新它 → 一段变两段，锚点 +1
                if (lineSegPendingAdd_) {
                    a.pts.insert(a.pts.begin() + lineSegIdx_, cur);
                    lineSegPendingAdd_ = false;
                } else {
                    a.pts[lineSegIdx_] = cur;
                }
            } else {
                // 锚点索引：0=起点、末位=终点，中间是 a.pts[k-1]
                if (lineAnchorIdx_ == 0) a.start = cur;
                else if (lineAnchorIdx_ == static_cast<int>(a.pts.size()) + 1) a.end = cur;
                else a.pts[lineAnchorIdx_ - 1] = cur;
            }
            a.arrowKind = fine ? ArrowKind::Curved : ArrowKind::Elbow;
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (dragArrowHandle_ >= 0 && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Arrow) {
            auto& a = items_[selectedItem_];
            if (!itemDragUndoPushed_) { pushUndo(); itemDragUndoPushed_ = true; }
            const D2D1_POINT_2F cur = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y));
            const bool fine = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (dragArrowHandle_ == 2) {
                // 拖中间点：不按 Shift 成折线、按 Shift 成曲线（曲线始终经过中间点）
                a.arrowMid = cur;
                a.arrowKind = fine ? ArrowKind::Curved : ArrowKind::Elbow;
            } else {
                // 头/尾端点：另一端与中间点都不动，只把当前端点跟到鼠标；2.B 取消 Shift 15° 吸附，全程自由角度不卡顿
                if (dragArrowHandle_ == 0) a.end = cur;
                else a.start = cur;
            }
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (rotatingTextItem_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
            auto& a = items_[selectedItem_];
            if (isRotatableToolOrdinal(static_cast<int>(a.tool))) {
                const D2D1_RECT_F lr = rotatableLocalRect(a, 4.0f * dpi_,
                                                          a.tool == Tool::Text, textSizeOf(a));
                D2D1_POINT_2F c = rectCenterF(lr);
                float pointer = static_cast<float>(std::atan2(pt.y - c.y, pt.x - c.x) * 180.0 / 3.14159265358979323846);
                float delta = pointer - rotateLastPointer_;
                if (delta > 180.0f) delta -= 360.0f;
                if (delta < -180.0f) delta += 360.0f;
                if (!itemDragUndoPushed_) { pushUndo(); itemDragUndoPushed_ = true; }
                // Shift 不再是 15° 吸附：改为 ×0.1 精细微调，指针极角保持连续，避免临界抖动
                a.textAngle += rotationStep(delta, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
                rotateLastPointer_ = pointer;
                dirty_ = true;
                renderCanvas();
            }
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
        if (cornerDragIdx_ >= 0 && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
            items_[selectedItem_].tool == Tool::Rect) {
            // 方形四角圆角柄：鼠标逆旋转回局部后按角平分线投影增量改半径（按下不动不跳变）
            auto& a = items_[selectedItem_];
            if (!itemDragUndoPushed_) { pushUndo(); itemDragUndoPushed_ = true; }
            const D2D1_RECT_F rc = makeNormRectF(a.start, a.end);
            const D2D1_POINT_2F localPt = toLocalPoint(
                D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)),
                rectCenterF(rc), a.textAngle);
            const float delta = cornerRadiusProjection(rc, cornerDragIdx_, localPt) - cornerDragStartProj_;
            const float lim = cornerRadiusLimit(rc);
            cornerDragShift_ = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const float newR = std::clamp(
                cornerDragStartR_[cornerDragIdx_] + delta, 0.0f, lim);
            if (cornerDragShift_) {
                for (int k = 0; k < 4; ++k)
                    a.cornerRadii[k] = newR;
            } else {
                a.cornerRadii[cornerDragIdx_] = newR;
            }
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (resizingItem_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
            // 右下角圆点整体缩放：按累计 factor 每帧从按下时快照重算，中心固定不动，杜绝累积误差
            if (!itemDragUndoPushed_) { pushUndo(); itemDragUndoPushed_ = true; }
            const float d = std::hypot(static_cast<float>(pt.x) - resizeItemCenter_.x,
                                       static_cast<float>(pt.y) - resizeItemCenter_.y);
            const float rawFactor = d / resizeItemBaseDist_;
            const float factor = std::clamp(rawFactor, 0.15f, 6.0f); // 几何缩放仍 6 倍封顶
            auto& a = items_[selectedItem_];
            a = resizeItemSnapshot_;
            const bool isAngle = (a.tool == Tool::Angle);
            scaleItemGeometry(resizeItemCenter_, factor, a.start, a.end, a.pts,
                              isAngle ? &a.angleEnd : nullptr,
                              isAngle ? &a.angleArcR : nullptr,
                              (a.tool == Tool::Rect) ? &a.cornerRadii : nullptr);
            // 序号圆圈半径由 width 派生；宽度用未截断的比值，一次拖动即可到上限（几何仍 6 倍）
            if (a.tool == Tool::Step)
                a.width = scaleClamped(resizeItemSnapshot_.width, rawFactor, 1.0f, 40.0f);
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (pendingSelect_) {
            float moved = std::hypot(static_cast<float>(pt.x - pendingPressPt_.x),
                                     static_cast<float>(pt.y - pendingPressPt_.y));
            if (moved >= 5.0f * dpi_) {
                if (tool_ == Tool::None || tool_ == Tool::Watermark) {
                    // 无激活标注工具或水印满铺模式：拖拽即选中并移动该图元（与截图模式一致）
                    pendingSelect_ = false;
                    if (pendingSelectIdx_ >= 0 && pendingSelectIdx_ < static_cast<int>(items_.size())) {
                        selectedItem_ = pendingSelectIdx_;
                        hoverItem_ = selectedItem_;
                        adoptSelectedTool(items_[selectedItem_].tool, tool_,
                                          lastShapeTool_, lastBrushTool_, lastMaskTool_);
                        if (items_[selectedItem_].tool == Tool::Magnifier ||
                            items_[selectedItem_].tool == Tool::Mosaic ||
                            items_[selectedItem_].tool == Tool::Blur ||
                            items_[selectedItem_].tool == Tool::SmartErase) {
                            ensureDesktopSnap(items_[selectedItem_].tool == Tool::Magnifier);
                        }
                        pushUndo();
                        itemDragUndoPushed_ = true;
                        moveItem(selectedItem_, static_cast<float>(pt.x - pendingPressPt_.x),
                                 static_cast<float>(pt.y - pendingPressPt_.y));
                        itemDragLast_ = pt;
                        movingItem_ = true;
                        layoutSubBar();
                        if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
                        SendMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
                        dirty_ = true;
                        renderCanvas();
                    }
                    pendingSelectIdx_ = -1;
                } else if (tool_ != Tool::Text && tool_ != Tool::Step && tool_ != Tool::Spotlight) {
                    // 未选中旧图元时直接按下拖拽：转为新建当前工具标注，避免误拖旧元素
                    pendingSelect_ = false;
                    pendingSelectIdx_ = -1;
                    selectedItem_ = -1;
                    hoverItem_ = -1;
                    laserPropActive_ = false;
                    layoutSubBar();
                    if (tool_ == Tool::Magnifier || tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) {
                        ensureDesktopSnap(tool_ == Tool::Magnifier);
                    }
                    drawing_ = true;
                    shiftLineActive_ = false;
                    shiftAnchorIdx_ = 0;
                    draftItem_ = PresItem{};
                    draftItem_.tool = tool_;
                    draftItem_.colorRgb = colorFor(tool_);
                    draftItem_.width = strokeWFor(tool_);
                    draftItem_.maskStrength = std::min(strokeWFor(tool_), kMaxMaskStrength);
                    draftItem_.zoom = activeZoom_;
            draftItem_.magnifierRect = magnifierRectMode_;
            draftItem_.distUnit = activeDistUnit_;
            draftItem_.distDecimals = activeDistDecimals_;
            draftItem_.distHasCustom = activeDistHasCustom_;
            draftItem_.distCustomValue = activeDistCustomVal_;
            draftItem_.angleRange = activeAngleRange_;
            draftItem_.angleUnit = activeAngleUnit_;
            draftItem_.angleDecimals = activeAngleDecimals_;
                    draftItem_.start = D2D1::Point2F(static_cast<float>(pendingPressPt_.x), static_cast<float>(pendingPressPt_.y));
                    float initEx = static_cast<float>(pt.x);
                    float initEy = static_cast<float>(pt.y);
                    const bool shiftDownNow = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (tool_ == Tool::Pen || tool_ == Tool::Highlighter ||
                        ((tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) && maskBrushMode_)) {
                        draftItem_.pts.push_back(draftItem_.start);
                        if (shiftDownNow) {
                            shiftLineActive_ = true;
                            shiftAnchorIdx_ = 0;
                        }
                        draftItem_.end = D2D1::Point2F(initEx, initEy);
                        draftItem_.pts.push_back(draftItem_.end);
                        if (tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                            buildMaskPatch(draftItem_);
                        }
                    } else {
                        draftItem_.end = D2D1::Point2F(initEx, initEy);
                    }
                    SendMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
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
            if (tool_ == Tool::Pen || tool_ == Tool::Highlighter ||
                ((tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) && !draftItem_.pts.empty())) {
                const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                bool updated = false;
                if (shiftDown && !draftItem_.pts.empty()) {
                    if (!shiftLineActive_) {
                        shiftLineActive_ = true;
                        shiftAnchorIdx_ = draftItem_.pts.size() - 1;
                    }
                    // 按住 Shift：从锚点到当前鼠标位置拉出 360° 任意角度笔直直线
                    D2D1_POINT_2F endPt{ ex, ey };
                    draftItem_.end = endPt;
                    draftItem_.pts.resize(shiftAnchorIdx_ + 1);
                    draftItem_.pts.push_back(endPt);
                    updated = true;
                } else {
                    shiftLineActive_ = false;
                    D2D1_POINT_2F p{ ex, ey };
                    if (draftItem_.pts.empty() ||
                        std::hypot(p.x - draftItem_.pts.back().x, p.y - draftItem_.pts.back().y) >= 2.0f) {
                        draftItem_.end = p;
                        draftItem_.pts.push_back(p);
                        updated = true;
                    }
                }
                if (updated) {
                    dirty_ = true;
                    if (tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                        ULONGLONG nowMs = GetTickCount64();
                        if (nowMs - lastDragRenderMs_ >= 12) {
                            lastDragRenderMs_ = nowMs;
                            buildMaskPatch(draftItem_);
                            renderCanvas();
                        }
                    } else if (tool_ == Tool::SmartErase || useGpuCanvas_) {
                        const ULONGLONG minInterval = useGpuCanvas_ ? 6 : 12;
                        ULONGLONG nowMs = GetTickCount64();
                        if (nowMs - lastDragRenderMs_ >= minInterval) {
                            lastDragRenderMs_ = nowMs;
                            renderCanvas();
                        }
                    }
                }
            } else {
                if (GetKeyState(VK_SHIFT) & 0x8000) {
                    float ddx = ex - draftItem_.start.x;
                    float ddy = ey - draftItem_.start.y;
                    if (tool_ == Tool::Rect || tool_ == Tool::Ellipse || tool_ == Tool::Triangle ||
                        (tool_ == Tool::Magnifier && draftItem_.magnifierRect)) {
                        float side = std::max(std::abs(ddx), std::abs(ddy));
                        ex = draftItem_.start.x + (ddx >= 0 ? side : -side);
                        ey = draftItem_.start.y + (ddy >= 0 ? side : -side);
                    } else if (tool_ == Tool::Line || tool_ == Tool::Distance ||
                               tool_ == Tool::Angle) {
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
                // 箭头绘制时 Shift 判「尾部尖 Tapered」，不再锁定 45° 方向（1.A）
                if (tool_ == Tool::Arrow) {
                    draftItem_.arrowTapered = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                }
                dirty_ = true;
                if (tool_ == Tool::Mosaic || tool_ == Tool::Blur) {
                    ULONGLONG nowMs = GetTickCount64();
                    if (nowMs - lastDragRenderMs_ >= 12) {
                        lastDragRenderMs_ = nowMs;
                        buildMaskPatch(draftItem_);
                        renderCanvas();
                    }
                } else if (tool_ == Tool::Magnifier || tool_ == Tool::SmartErase || useGpuCanvas_) {
                    const ULONGLONG minInterval = useGpuCanvas_ ? 6 : 12;
                    ULONGLONG nowMs = GetTickCount64();
                    if (nowMs - lastDragRenderMs_ >= minInterval) {
                        lastDragRenderMs_ = nowMs;
                        renderCanvas();
                    }
                }
            }
        } else if (tool_ == Tool::Spotlight || ((tool_ == Tool::Mosaic || tool_ == Tool::Blur || tool_ == Tool::SmartErase) && maskBrushMode_)) {
            hoverItem_ = -1;
            dirty_ = true;
        } else if (!textEditing_) {
            int prevHover = hoverItem_;
            hoverItem_ = hitTestItem(pt);
            if (hoverItem_ != prevHover) {
                SendMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd),
                             MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
            }
        } else {
            hoverItem_ = -1;
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd) {
            distEditSelecting_ = false;
            textSelecting_ = textDraggingBox_ = textResizingBox_ = false;
            angleDragHandle_ = distDragHandle_ = cornerDragIdx_ = -1;
            triAnchorIdx_ = triSegIdx_ = -1;
            triSegPendingAdd_ = false;
            dragArrowHandle_ = -1;
            lineAnchorIdx_ = lineSegIdx_ = -1;
            lineSegPendingAdd_ = false;
            rotatingTextItem_ = resizingTextItem_ = resizingItem_ = false;
            pendingSelect_ = false;
            pendingSelectIdx_ = -1;
            movingItem_ = drawing_ = shiftLineActive_ = itemDragUndoPushed_ = false;
            dirty_ = true;
        }
        return 0;

    case WM_LBUTTONUP:
        if (distEditSelecting_) {
            distEditSelecting_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (textSelecting_ || textDraggingBox_ || textResizingBox_) {
            textSelecting_ = false;
            textDraggingBox_ = false;
            textResizingBox_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (angleDragHandle_ >= 0) {
            angleDragHandle_ = -1;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (distDragHandle_ >= 0) {
            distDragHandle_ = -1;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (cornerDragIdx_ >= 0) {
            cornerDragIdx_ = -1;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (triAnchorIdx_ >= 0 || triSegIdx_ >= 0) {
            triAnchorIdx_ = -1;
            triSegIdx_ = -1;
            triSegPendingAdd_ = false;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (dragArrowHandle_ >= 0) {
            dragArrowHandle_ = -1;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (lineAnchorIdx_ >= 0 || lineSegIdx_ >= 0) {
            lineAnchorIdx_ = -1;
            lineSegIdx_ = -1;
            lineSegPendingAdd_ = false;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (rotatingTextItem_) {
            rotatingTextItem_ = false;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (resizingTextItem_) {
            resizingTextItem_ = false;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (resizingItem_) {
            resizingItem_ = false;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            return 0;
        }
        if (pendingSelect_) {
            const int selIdx = pendingSelectIdx_;
            pendingSelect_ = false;
            pendingSelectIdx_ = -1;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (selIdx >= 0 && selIdx < static_cast<int>(items_.size())) {
                selectedItem_ = selIdx;
                hoverItem_ = selectedItem_;
                adoptSelectedTool(items_[selectedItem_].tool, tool_,
                                  lastShapeTool_, lastBrushTool_, lastMaskTool_);
                layoutSubBar();
                if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
                dirty_ = true;
                renderCanvas();
                SendMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
            }
            return 0;
        }
        if (movingItem_) {
            const bool wasUndoPushed = itemDragUndoPushed_;
            movingItem_ = false;
            itemDragUndoPushed_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            // 若拖动的是马赛克/模糊/智能橡皮擦块，松手时按新位置刷新局部遮挡像素（放大镜直接走整屏缓存零闪烁实时渲染）
            if (wasUndoPushed && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
                auto& it = items_[selectedItem_];
                if (it.tool == Tool::Mosaic || it.tool == Tool::Blur || it.tool == Tool::SmartErase) {
                    buildMaskPatch(it);
                }
            }
            dirty_ = true;
            renderCanvas();
            return 0;
        }
        if (drawing_) {
            drawing_ = false;
            shiftLineActive_ = false;
            shiftAnchorIdx_ = 0;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (draftItem_.tool == Tool::Angle) {
                float span = std::hypot(draftItem_.end.x - draftItem_.start.x, draftItem_.end.y - draftItem_.start.y);
                if (span >= 6.0f * dpi_) {
                    angleWaitingSecondArm_ = true;
                    draftItem_.angleEnd = draftItem_.end;
                } else {
                    angleWaitingSecondArm_ = false;
                    draftItem_ = PresItem{};
                }
                dirty_ = true;
                renderCanvas();
                return 0;
            }
            if (draftItem_.tool != Tool::Spotlight) {
                float span = std::hypot(draftItem_.end.x - draftItem_.start.x, draftItem_.end.y - draftItem_.start.y);
                if (draftItem_.tool == Tool::Magnifier && span < 8.0f * dpi_) {
                    D2D1_POINT_2F c = draftItem_.start;
                    if (draftItem_.magnifierRect) {
                        draftItem_.start = D2D1::Point2F(c.x - 75.0f * dpi_, c.y - 45.0f * dpi_);
                        draftItem_.end   = D2D1::Point2F(c.x + 75.0f * dpi_, c.y + 45.0f * dpi_);
                        span = 150.0f * dpi_;
                    } else {
                        const float defR = 58.0f * dpi_;
                        draftItem_.start = D2D1::Point2F(c.x - defR, c.y - defR);
                        draftItem_.end   = D2D1::Point2F(c.x + defR, c.y + defR);
                        span = defR * 2.0f;
                    }
                }
                const bool isMaskBrush = (draftItem_.tool == Tool::Mosaic || draftItem_.tool == Tool::Blur || draftItem_.tool == Tool::SmartErase) &&
                                         !draftItem_.pts.empty();
                bool valid = (draftItem_.tool == Tool::Pen || draftItem_.tool == Tool::Highlighter)
                           ? (draftItem_.pts.size() >= 2)
                           : (isMaskBrush ? true : (span >= 4.0f));
                if (valid) {
                    const bool needPatch = (draftItem_.tool == Tool::Mosaic || draftItem_.tool == Tool::Blur || draftItem_.tool == Tool::SmartErase);
                    if (needPatch) {
                        buildMaskPatch(draftItem_);
                    }
                    if (!needPatch || hasImage(draftItem_.maskImg)) {
                        pushUndo();
                        items_.push_back(std::move(draftItem_));
                        selectedItem_ = -1;
                        hoverItem_ = -1;
                        layoutSubBar();
                        if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
                    }
                }
            }
            draftItem_ = PresItem{};
            SendMessageW(hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
            dirty_ = true;
            renderCanvas();
        }
        return 0;

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        if (tool_ == Tool::Spotlight) {
            spotlightRadius_ = wheelScaleStep(spotlightRadius_, delta, 18.0f, 70.0f, 380.0f);
            dirty_ = true;
            renderCanvas();
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return 0;
        }
        if (!textEditing_ && selectedItem_ < 0 && tool_ == Tool::Watermark) {
            activeWmFontSize_ = wheelScaleStep(activeWmFontSize_, delta, 2.0f, kMinFontSize, kMaxFontSize);
            syncWatermarkToItems(true);
            dirty_ = true;
            renderCanvas();
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return 0;
        }
        auto pushWheelUndoOnce = [&](int itemIdx) {
            const ULONGLONG nowMs = GetTickCount64();
            if (itemIdx != wheelUndoItem_ || nowMs - wheelUndoAtMs_ > 400) {
                pushUndo();
            }
            wheelUndoItem_ = itemIdx;
            wheelUndoAtMs_ = nowMs;
        };
        const bool selIsMag = (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size()) &&
                               items_[selectedItem_].tool == Tool::Magnifier);
        if (tool_ == Tool::Magnifier || selIsMag) {
            float curZ = selIsMag ? items_[selectedItem_].zoom : activeZoom_;
            float nextZ = std::clamp(std::round((curZ + (delta > 0 ? 0.2f : -0.2f)) * 10.0f) * 0.1f, kMinZoom, kMaxZoom);
            if (!selIsMag) activeZoom_ = nextZ;
            if (selIsMag) {
                pushWheelUndoOnce(selectedItem_);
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
            float nextFs = wheelScaleStep(curFs, delta, 2.0f, kMinFontSize, kMaxFontSize);
            if (!selIsText) activeFontSize_ = nextFs;
            if (selIsText) {
                pushWheelUndoOnce(selectedItem_);
                items_[selectedItem_].fontSize = nextFs;
            }
            if (textEditing_) updateImePos();
            dirty_ = true;
            renderCanvas();
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return 0;
        }
        // 滚轮 = 操作工具条滑动条；选中优先，未选中调默认值。放大镜滚轮在上面已单独处理（只改内部倍率，3.C）。
        // 遮挡强度与大小已拆成两个字段：马赛克/模糊只改强度并重烘焙，笔刷直径与几何不动；
        // 智能橡皮擦没有强度参数，滚轮不反应；其余工具仍改 width（线宽/画笔粗细）。
        const auto isStrokeTool = [](Tool t) {
            return t == Tool::Arrow || t == Tool::Line || t == Tool::Step ||
                   t == Tool::Mosaic || t == Tool::Blur || t == Tool::SmartErase ||
                   t == Tool::Pen || t == Tool::Highlighter ||
                   t == Tool::Angle || t == Tool::Distance || t == Tool::Triangle ||
                   t == Tool::Rect || t == Tool::Ellipse;
        };
        const bool hasSelItem = (!textEditing_ && selectedItem_ >= 0 &&
                                selectedItem_ < static_cast<int>(items_.size()));
        const auto selTool = hasSelItem ? items_[selectedItem_].tool : tool_;
        if (hasSelItem && selTool == Tool::SmartErase) return 0;
        if (hasSelItem && (selTool == Tool::Mosaic || selTool == Tool::Blur)) {
            const float nextS = wheelScaleStep(items_[selectedItem_].maskStrength, delta, 1.0f, 1.0f, kMaxMaskStrength);
            pushWheelUndoOnce(selectedItem_);
            items_[selectedItem_].maskStrength = nextS;
            ensureDesktopSnap(false);
            buildMaskPatch(items_[selectedItem_]);
            dirty_ = true;
            renderCanvas();
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return 0;
        }
        const bool selIsStroke = hasSelItem && isStrokeTool(selTool);
        if (selIsStroke || (!hasSelItem && isStrokeTool(tool_))) {
            const float curW = selIsStroke ? items_[selectedItem_].width : strokeWFor(tool_);
            const bool maskTool = (selTool == Tool::Mosaic || selTool == Tool::Blur || selTool == Tool::SmartErase);
            const float nextW = wheelScaleStep(curW, delta, 1.0f, 1.0f,
                                              maskTool ? kMaxMaskStrength : 40.0f);
            if (!selIsStroke) strokeWFor(tool_) = nextW;
            if (selIsStroke) {
                pushWheelUndoOnce(selectedItem_);
                items_[selectedItem_].width = nextW;
            }
            dirty_ = true;
            renderCanvas();
            if (subBarHwnd_) InvalidateRect(subBarHwnd_, nullptr, FALSE);
            return 0;
        }
        break;
    }

    case WM_CHAR:
        if (wmEditing_) {
            handleWmEditChar(static_cast<wchar_t>(wp));
            return 0;
        }
        if (distEditing_) {
            handleDistEditChar(static_cast<wchar_t>(wp));
            return 0;
        }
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
        if (wmEditing_) {
            handleWmEditKey(wp, ctrl, shift);
            return 0;
        }
        if (distEditing_) {
            handleDistEditKey(wp, ctrl, shift);
            return 0;
        }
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

    case WM_APP_LASER_UPDATE:
        laserRenderPending_ = false;
        if (active_ && dirty_) {
            const ULONGLONG nowMs = GetTickCount64();
            const ULONGLONG minInterval = useGpuCanvas_ ? 6 : 12;
            if (nowMs - lastDragRenderMs_ >= minInterval) {
                lastDragRenderMs_ = nowMs;
                renderCanvas();
            }
        }
        return 0;

    case WM_APP_HIDE_LASER_PROP:
        if (active_ && laserPropActive_) {
            laserPropActive_ = false;
            layoutSubBar();
            dirty_ = true;
            renderCanvas();
        }
        return 0;

    case WM_HOTKEY:
        if (wp == kHkPresExit) {
            if (angleWaitingSecondArm_) {
                angleWaitingSecondArm_ = false;
                draftItem_ = PresItem{};
                dirty_ = true;
                renderCanvas();
            } else if (wmEditing_) {
                int wi = findWatermarkItem();
                if (wi >= 0) items_[wi].text = activeWmText_;
                commitWmTextEdit(false);
            } else if (distEditing_) {
                commitDistEdit(false);
            } else if (textEditing_) {
                commitTextEdit(true);
            } else if (selectedItem_ >= 0) {
                selectedItem_ = -1;
                layoutSubBar();
                dirty_ = true;
                renderCanvas();
            } else if (!clickThrough_ && tool_ == Tool::Spotlight) {
                tool_ = (prevTool_ == Tool::Spotlight) ? Tool::None : prevTool_;
                layoutSubBar();
                dirty_ = true;
                renderCanvas();
                if (barHwnd_) InvalidateRect(barHwnd_, nullptr, FALSE);
            } else {
                stop();
            }
        } else if (wp == kHkPresPass) {
            if (!textEditing_ && !distEditing_ && !wmEditing_) {
                drawing_ = false;
                onMainButtonClick(MbPass);
            }
        }
        return 0;

    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            if (draggingBar_) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return TRUE;
            }
            POINT scr{};
            GetCursorPos(&scr);
            ScreenToClient(hwnd, &scr);
            SetCursor(LoadCursorW(nullptr, hitMainButton(scr) >= 0 ? IDC_HAND : IDC_SIZEALL));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (draggingBar_ || barDragCandidate_) {
            POINT scr{};
            GetCursorPos(&scr);
            if (!draggingBar_) {
                float moved = std::hypot(static_cast<float>(scr.x - barDragPressScr_.x),
                                         static_cast<float>(scr.y - barDragPressScr_.y));
                if (moved >= 5.0f * dpi_) {
                    draggingBar_ = true;
                    barDragCandidate_ = false;
                    downMain_ = -1;
                    hoverMain_ = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                }
            }
            if (draggingBar_) {
                int nx = barDragOrigPos_.x + (scr.x - barDragPressScr_.x);
                int ny = barDragOrigPos_.y + (scr.y - barDragPressScr_.y);
                nx = std::clamp<int>(nx, virtualBounds_.left + 4,
                                     std::max<int>(virtualBounds_.left + 4, virtualBounds_.right - barW_ - 4));
                ny = std::clamp<int>(ny, virtualBounds_.top + 4,
                                     std::max<int>(virtualBounds_.top + 4, virtualBounds_.bottom - barH_ - 4));
                SetWindowPos(hwnd, HWND_TOPMOST, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
                repositionAttachedBars();
                dirty_ = true;
                renderCanvas();
                return 0;
            }
        }
        int hit = hitMainButton(pt);
        if (hit != hoverMain_) {
            hoverMain_ = hit;
            hoverSub_ = -1;
            hoverOutline_ = -1;
            hoverSlider_ = false;
            hoverOutlineSlider_ = false;
            hoverWmAngle_ = false;
            hoverWmOpacity_ = false;
            InvalidateRect(hwnd, nullptr, FALSE);
            dirty_ = true;
            renderCanvas();
        }
        TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (!draggingBar_) {
            hoverMain_ = downMain_ = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
            dirty_ = true;
            renderCanvas();
        }
        return 0;

    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitMainButton(pt);
        POINT scr{};
        GetCursorPos(&scr);
        RECT barRc{};
        GetWindowRect(hwnd, &barRc);
        barDragPressScr_ = scr;
        barDragOrigPos_ = POINT{ barRc.left, barRc.top };
        if (hit < 0) {
            draggingBar_ = true;
            barDragCandidate_ = false;
            downMain_ = -1;
            hoverMain_ = -1;
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
        } else {
            downMain_ = hit;
            barDragCandidate_ = true;
            draggingBar_ = false;
        }
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_RBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (hitMainButton(pt) == MbLaser) {
            // 右键点击“激”可随时展开/收起激光笔颜色与粗细设置条（穿透状态下也能随时换色）
            if (!showLaser_) {
                showLaser_ = true;
                laserPropActive_ = true;
            } else {
                laserPropActive_ = !laserPropActive_;
            }
            layoutSubBar();
            dirty_ = true;
            renderCanvas();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd) {
            draggingBar_ = false;
            barDragCandidate_ = false;
            downMain_ = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONUP: {
        const bool wasDragging = draggingBar_;
        const int was = downMain_;
        draggingBar_ = false;
        barDragCandidate_ = false;
        downMain_ = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitMainButton(pt);
        InvalidateRect(hwnd, nullptr, FALSE);
        if (!wasDragging && hit >= 0 && hit == was) onMainButtonClick(hit);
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
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            int hit = hitSubButton(pt);
            bool onWmEdit = (hit >= 0 && hit < static_cast<int>(subBtns_.size()) &&
                             subBtns_[hit].id == SubBtnId::WatermarkText && wmEditing_);
            SetCursor(LoadCursorW(nullptr, onWmEdit ? IDC_IBEAM : IDC_HAND));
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
            hoverWmAngle_ = false;
            hoverWmOpacity_ = false;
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
            if (wmEditing_) commitWmTextEdit(true);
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

    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd) {
            draggingSlider_ = false;
            sliderUndoPushed_ = false;
            downSub_ = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONUP: {
        const bool wasDragging = draggingSlider_;
        const bool wasUndoPushed = sliderUndoPushed_;
        const int was = downSub_;
        draggingSlider_ = false;
        sliderUndoPushed_ = false;
        downSub_ = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (wasDragging) {
            // 若拖动调节了已选中马赛克/模糊/智能橡皮擦块的强度/笔刷大小，松手时立即重新渲染
            if (wasUndoPushed && !textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(items_.size())) {
                auto& it = items_[selectedItem_];
                if (it.tool == Tool::Mosaic || it.tool == Tool::Blur || it.tool == Tool::SmartErase) {
                    buildMaskPatch(it);
                    dirty_ = true;
                    renderCanvas();
                }
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitSubButton(pt);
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
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            int hit = hitOutlineButton(pt);
            bool onDistEdit = (distEditing_ && distEditInBar_ && hit >= 0 &&
                               hit < static_cast<int>(outlineBtns_.size()) &&
                               outlineBtns_[hit].id == SubBtnId::DistCustom);
            SetCursor(LoadCursorW(nullptr, onDistEdit ? IDC_IBEAM : IDC_HAND));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (draggingOutlineSlider_) {
            applyOutlineSliderFromX(pt.x);
            return 0;
        }
        if (draggingWmAngle_) {
            applyWmAngleFromX(pt.x);
            return 0;
        }
        if (draggingWmOpacity_) {
            applyWmOpacityFromX(pt.x);
            return 0;
        }
        int hit = hitOutlineButton(pt);
        bool onSl = (hit < 0 && rectW(outlineSliderHit_) > 0 && PtInRect(&outlineSliderHit_, pt));
        bool onWmAng = (hit < 0 && rectW(wmAngleHit_) > 0 && PtInRect(&wmAngleHit_, pt));
        bool onWmOpa = (hit < 0 && !onWmAng && rectW(wmOpacityHit_) > 0 && PtInRect(&wmOpacityHit_, pt));
        if (hit != hoverOutline_ || onSl != hoverOutlineSlider_ ||
            onWmAng != hoverWmAngle_ || onWmOpa != hoverWmOpacity_) {
            hoverOutline_ = hit;
            hoverOutlineSlider_ = onSl;
            hoverWmAngle_ = onWmAng;
            hoverWmOpacity_ = onWmOpa;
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
        if (!draggingOutlineSlider_ && !draggingWmAngle_ && !draggingWmOpacity_) {
            hoverOutline_ = downOutline_ = -1;
            hoverOutlineSlider_ = false;
            hoverWmAngle_ = false;
            hoverWmOpacity_ = false;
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
        if (rectW(wmAngleHit_) > 0 && PtInRect(&wmAngleHit_, pt)) {
            if (wmEditing_) commitWmTextEdit(true);
            draggingWmAngle_ = true;
            sliderUndoPushed_ = false;
            SetCapture(hwnd);
            applyWmAngleFromX(pt.x);
            return 0;
        }
        if (rectW(wmOpacityHit_) > 0 && PtInRect(&wmOpacityHit_, pt)) {
            if (wmEditing_) commitWmTextEdit(true);
            draggingWmOpacity_ = true;
            sliderUndoPushed_ = false;
            SetCapture(hwnd);
            applyWmOpacityFromX(pt.x);
            return 0;
        }
        downOutline_ = hitOutlineButton(pt);
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd) {
            draggingOutlineSlider_ = false;
            draggingWmAngle_ = false;
            draggingWmOpacity_ = false;
            sliderUndoPushed_ = false;
            downOutline_ = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONUP: {
        const bool wasDragging = (draggingOutlineSlider_ || draggingWmAngle_ || draggingWmOpacity_);
        const int was = downOutline_;
        draggingOutlineSlider_ = false;
        draggingWmAngle_ = false;
        draggingWmOpacity_ = false;
        sliderUndoPushed_ = false;
        downOutline_ = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        if (wasDragging) {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int hit = hitOutlineButton(pt);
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
