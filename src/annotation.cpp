#include "annotation.h"
#include "lang.h"
#include "capture.h"
#include "smart_erase.h"
#include <cstdlib>
#include <cwctype>

namespace yg {

namespace {

float distPointToSegment(D2D1_POINT_2F p, D2D1_POINT_2F a, D2D1_POINT_2F b) {
    float dx = b.x - a.x;
    float dy = b.y - a.y;
    float len2 = dx * dx + dy * dy;
    if (len2 < 1e-4f) {
        return std::hypot(p.x - a.x, p.y - a.y);
    }
    float t = std::clamp(((p.x - a.x) * dx + (p.y - a.y) * dy) / len2, 0.0f, 1.0f);
    float px = a.x + t * dx;
    float py = a.y + t * dy;
    return std::hypot(p.x - px, p.y - py);
}

D2D1_RECT_F makeNormRectF(D2D1_POINT_2F a, D2D1_POINT_2F b) {
    return D2D1::RectF(std::min(a.x, b.x), std::min(a.y, b.y),
                       std::max(a.x, b.x), std::max(a.y, b.y));
}

D2D1_SIZE_F measureTextBounds(const std::wstring& text, float fontSize, bool bold, bool italic,
                              const std::wstring& fontFamily) {
    if (text.empty() || !gfx().init()) return D2D1::SizeF(40.0f, fontSize * 1.4f);
    auto layout = AnnotationDocument::createTextLayout(text, fontSize, bold, italic, fontFamily);
    if (!layout) return D2D1::SizeF(80.0f, fontSize * 1.4f);
    DWRITE_TEXT_METRICS tm{};
    layout->GetMetrics(&tm);
    return D2D1::SizeF(std::max(24.0f, tm.widthIncludingTrailingWhitespace + 8.0f),
                       std::max(fontSize * 1.3f, tm.height + 6.0f));
}

// 轻量 2-pass BoxBlur（3次迭代近似高斯模糊），直接操作局部 BGRA 图像块
void boxBlurBGRA(std::vector<uint8_t>& buf, int w, int h, int radius) {
    if (w <= 1 || h <= 1 || radius < 1) return;
    radius = std::min(radius, std::max(1, std::min(w, h) / 2));
    std::vector<uint8_t> tmp(buf.size());

    for (int iter = 0; iter < 3; ++iter) {
        // 水平方向
        for (int y = 0; y < h; ++y) {
            int sumB = 0, sumG = 0, sumR = 0;
            const int win = radius * 2 + 1;
            const uint8_t* row = buf.data() + static_cast<size_t>(y) * w * 4;
            uint8_t* dst = tmp.data() + static_cast<size_t>(y) * w * 4;

            for (int k = -radius; k <= radius; ++k) {
                int x = std::clamp(k, 0, w - 1);
                sumB += row[x * 4 + 0];
                sumG += row[x * 4 + 1];
                sumR += row[x * 4 + 2];
            }
            for (int x = 0; x < w; ++x) {
                dst[x * 4 + 0] = static_cast<uint8_t>(sumB / win);
                dst[x * 4 + 1] = static_cast<uint8_t>(sumG / win);
                dst[x * 4 + 2] = static_cast<uint8_t>(sumR / win);
                dst[x * 4 + 3] = 255;

                int xOut = std::clamp(x - radius, 0, w - 1);
                int xIn  = std::clamp(x + radius + 1, 0, w - 1);
                sumB += row[xIn * 4 + 0] - row[xOut * 4 + 0];
                sumG += row[xIn * 4 + 1] - row[xOut * 4 + 1];
                sumR += row[xIn * 4 + 2] - row[xOut * 4 + 2];
            }
        }
        // 垂直方向
        for (int x = 0; x < w; ++x) {
            int sumB = 0, sumG = 0, sumR = 0;
            const int win = radius * 2 + 1;
            for (int k = -radius; k <= radius; ++k) {
                int y = std::clamp(k, 0, h - 1);
                const uint8_t* p = tmp.data() + (static_cast<size_t>(y) * w + x) * 4;
                sumB += p[0]; sumG += p[1]; sumR += p[2];
            }
            for (int y = 0; y < h; ++y) {
                uint8_t* d = buf.data() + (static_cast<size_t>(y) * w + x) * 4;
                d[0] = static_cast<uint8_t>(sumB / win);
                d[1] = static_cast<uint8_t>(sumG / win);
                d[2] = static_cast<uint8_t>(sumR / win);
                d[3] = 255;

                int yOut = std::clamp(y - radius, 0, h - 1);
                int yIn  = std::clamp(y + radius + 1, 0, h - 1);
                const uint8_t* pOut = tmp.data() + (static_cast<size_t>(yOut) * w + x) * 4;
                const uint8_t* pIn  = tmp.data() + (static_cast<size_t>(yIn) * w + x) * 4;
                sumB += pIn[0] - pOut[0];
                sumG += pIn[1] - pOut[1];
                sumR += pIn[2] - pOut[2];
            }
        }
    }
}

// 构建按世界像素网格对齐的局部马赛克图块（避免涂抹扩大包围盒时方块网格抖动）
ImageBuffer buildWorldAlignedMosaicPatch(const ImageBuffer& fullImg, const RECT& worldRc, int block) {
    ImageBuffer patch;
    int x0 = std::clamp<int>(worldRc.left, 0, fullImg.width);
    int y0 = std::clamp<int>(worldRc.top, 0, fullImg.height);
    int x1 = std::clamp<int>(worldRc.right, x0, fullImg.width);
    int y1 = std::clamp<int>(worldRc.bottom, y0, fullImg.height);
    int w = x1 - x0;
    int h = y1 - y0;
    if (w <= 0 || h <= 0) return patch;

    block = std::clamp(block, 6, 44);
    patch.width = w;
    patch.height = h;
    patch.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);

    int gy0 = (y0 / block) * block;
    int gx0 = (x0 / block) * block;
    for (int gy = gy0; gy < y1; gy += block) {
        int gyEnd = std::min(fullImg.height, gy + block);
        int dy0 = std::max(y0, gy);
        int dy1 = std::min(y1, gyEnd);
        for (int gx = gx0; gx < x1; gx += block) {
            int gxEnd = std::min(fullImg.width, gx + block);
            int dx0 = std::max(x0, gx);
            int dx1 = std::min(x1, gxEnd);
            uint64_t sb = 0, sg = 0, sr = 0;
            uint64_t cnt = 0;
            for (int py = gy; py < gyEnd; ++py) {
                const uint8_t* srcRow = fullImg.pixels.data() + (static_cast<size_t>(py) * fullImg.width + gx) * 4;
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
                uint8_t* dstRow = patch.pixels.data() + (static_cast<size_t>(py - y0) * w + (dx0 - x0)) * 4;
                for (int px = 0; px < dx1 - dx0; ++px) {
                    dstRow[px * 4 + 0] = b;
                    dstRow[px * 4 + 1] = g;
                    dstRow[px * 4 + 2] = r;
                    dstRow[px * 4 + 3] = 255;
                }
            }
        }
    }
    return patch;
}

// 2x 降采样辅助（大区域高斯模糊降采样后处理提速 4 倍且边缘柔和）
ImageBuffer downsampleHalfBGRA(const ImageBuffer& src) {
    ImageBuffer dst;
    if (src.width < 4 || src.height < 4) return src;
    dst.width = std::max(2, src.width / 2);
    dst.height = std::max(2, src.height / 2);
    dst.pixels.resize(static_cast<size_t>(dst.width) * static_cast<size_t>(dst.height) * 4);
    for (int y = 0; y < dst.height; ++y) {
        int sy0 = std::min(src.height - 1, y * 2);
        int sy1 = std::min(src.height - 1, sy0 + 1);
        const uint8_t* r0 = src.pixels.data() + static_cast<size_t>(sy0) * src.width * 4;
        const uint8_t* r1 = src.pixels.data() + static_cast<size_t>(sy1) * src.width * 4;
        uint8_t* out = dst.pixels.data() + static_cast<size_t>(y) * dst.width * 4;
        for (int x = 0; x < dst.width; ++x) {
            int sx0 = std::min(src.width - 1, x * 2) * 4;
            int sx1 = std::min(src.width - 1, x * 2 + 1) * 4;
            out[x * 4 + 0] = static_cast<uint8_t>((r0[sx0 + 0] + r0[sx1 + 0] + r1[sx0 + 0] + r1[sx1 + 0]) >> 2);
            out[x * 4 + 1] = static_cast<uint8_t>((r0[sx0 + 1] + r0[sx1 + 1] + r1[sx0 + 1] + r1[sx1 + 1]) >> 2);
            out[x * 4 + 2] = static_cast<uint8_t>((r0[sx0 + 2] + r0[sx1 + 2] + r1[sx0 + 2] + r1[sx1 + 2]) >> 2);
            out[x * 4 + 3] = 255;
        }
    }
    return dst;
}

// 使用 D2D BitmapBrush 沿自由画笔路径无锯齿圆角描边渲染局部马赛克/模糊图块
void strokePatchAlongPoints(ID2D1RenderTarget* rt, const ImageBuffer& patch,
                            float worldX, float worldY, float scaleX, float scaleY,
                            const std::vector<D2D1_POINT_2F>& points, float brushDiam, D2D1_POINT_2F off) {
    if (patch.empty() || points.empty()) return;
    D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    ComPtr<ID2D1Bitmap> bmp;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(patch.width, patch.height),
                                patch.pixels.data(), static_cast<UINT32>(patch.stride()), bmpProps, &bmp))) {
        return;
    }
    D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
        D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    ComPtr<ID2D1BitmapBrush> brush;
    if (FAILED(rt->CreateBitmapBrush(bmp.Get(), bbp, &brush))) return;
    brush->SetTransform(D2D1::Matrix3x2F::Scale(scaleX, scaleY) *
                        D2D1::Matrix3x2F::Translation(worldX + off.x, worldY + off.y));

    if (points.size() == 1) {
        float r = brushDiam * 0.5f;
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(points[0].x + off.x, points[0].y + off.y), r, r), brush.Get());
        return;
    }

    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1StrokeStyle> style;
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &style);
    if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo))) {
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(geo->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(points[0].x + off.x, points[0].y + off.y), D2D1_FIGURE_BEGIN_HOLLOW);
            for (size_t i = 1; i < points.size(); ++i) {
                sink->AddLine(D2D1::Point2F(points[i].x + off.x, points[i].y + off.y));
            }
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            rt->DrawGeometry(geo.Get(), brush.Get(), brushDiam, style.Get());
        }
    }
}

void drawMosaicRect(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                    const D2D1_RECT_F& worldRc, float strokeWidth, D2D1_POINT_2F off) {
    RECT rc{
        std::clamp<int>(static_cast<int>(worldRc.left), 0, fullImg.width),
        std::clamp<int>(static_cast<int>(worldRc.top), 0, fullImg.height),
        std::clamp<int>(static_cast<int>(worldRc.right), 0, fullImg.width),
        std::clamp<int>(static_cast<int>(worldRc.bottom), 0, fullImg.height),
    };
    if (rectW(rc) <= 0 || rectH(rc) <= 0) return;

    const int block = std::clamp<int>(static_cast<int>(strokeWidth * 2.0f + 4.0f), 6, 44);
    ImageBuffer patch = buildWorldAlignedMosaicPatch(fullImg, rc, block);
    if (patch.empty()) return;

    D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    ComPtr<ID2D1Bitmap> bmp;
    if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(patch.width, patch.height),
                                   patch.pixels.data(), static_cast<UINT32>(patch.stride()), bmpProps, &bmp))) {
        D2D1_RECT_F dst = D2D1::RectF(
            static_cast<float>(rc.left) + off.x, static_cast<float>(rc.top) + off.y,
            static_cast<float>(rc.right) + off.x, static_cast<float>(rc.bottom) + off.y);
        rt->DrawBitmap(bmp.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
    }
}

void drawMosaicStroke(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                      const std::vector<D2D1_POINT_2F>& points, float strokeWidth, D2D1_POINT_2F off) {
    if (fullImg.empty() || points.empty()) return;
    const float brushDiam = maskBrushDiameter(strokeWidth);
    const float rad = brushDiam * 0.5f + 2.0f;
    float x0 = points[0].x, x1 = x0, y0 = points[0].y, y1 = y0;
    for (const auto& p : points) {
        x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
        y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
    }
    RECT rc{
        std::clamp<int>(static_cast<int>(std::floor(x0 - rad)), 0, fullImg.width),
        std::clamp<int>(static_cast<int>(std::floor(y0 - rad)), 0, fullImg.height),
        std::clamp<int>(static_cast<int>(std::ceil(x1 + rad)), 0, fullImg.width),
        std::clamp<int>(static_cast<int>(std::ceil(y1 + rad)), 0, fullImg.height),
    };
    const int block = std::clamp<int>(static_cast<int>(strokeWidth * 2.0f + 4.0f), 6, 44);
    ImageBuffer patch = buildWorldAlignedMosaicPatch(fullImg, rc, block);
    strokePatchAlongPoints(rt, patch, static_cast<float>(rc.left), static_cast<float>(rc.top),
                           1.0f, 1.0f, points, brushDiam, off);
}

void drawBlurRect(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                  const D2D1_RECT_F& worldRc, float strokeWidth, D2D1_POINT_2F off) {
    RECT rc{
        std::clamp<int>(static_cast<int>(worldRc.left), 0, fullImg.width),
        std::clamp<int>(static_cast<int>(worldRc.top), 0, fullImg.height),
        std::clamp<int>(static_cast<int>(worldRc.right), 0, fullImg.width),
        std::clamp<int>(static_cast<int>(worldRc.bottom), 0, fullImg.height),
    };
    if (rectW(rc) < 2 || rectH(rc) < 2) return;

    ImageBuffer patch = cropImage(fullImg, rc);
    if (patch.empty()) return;

    const int radius = std::clamp<int>(static_cast<int>(strokeWidth * 1.4f + 3.0f), 4, 30);
    if (patch.width >= 64 && patch.height >= 64) {
        patch = downsampleHalfBGRA(patch);
        boxBlurBGRA(patch.pixels, patch.width, patch.height, std::max(2, radius / 2));
    } else {
        boxBlurBGRA(patch.pixels, patch.width, patch.height, radius);
    }

    D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    ComPtr<ID2D1Bitmap> bmp;
    if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(patch.width, patch.height),
                                   patch.pixels.data(), static_cast<UINT32>(patch.stride()), bmpProps, &bmp))) {
        D2D1_RECT_F dst = D2D1::RectF(
            static_cast<float>(rc.left) + off.x, static_cast<float>(rc.top) + off.y,
            static_cast<float>(rc.right) + off.x, static_cast<float>(rc.bottom) + off.y);
        rt->DrawBitmap(bmp.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }
}

void drawBlurStroke(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                    const std::vector<D2D1_POINT_2F>& points, float strokeWidth, D2D1_POINT_2F off) {
    if (fullImg.empty() || points.empty()) return;
    const float brushDiam = maskBrushDiameter(strokeWidth);
    const int radius = std::clamp<int>(static_cast<int>(strokeWidth * 1.4f + 3.0f), 4, 30);
    const float pad = brushDiam * 0.5f + static_cast<float>(radius) + 2.0f;

    float x0 = points[0].x, x1 = x0, y0 = points[0].y, y1 = y0;
    for (const auto& p : points) {
        x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
        y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
    }
    RECT rc{
        std::clamp<int>(static_cast<int>(std::floor(x0 - pad)), 0, fullImg.width),
        std::clamp<int>(static_cast<int>(std::floor(y0 - pad)), 0, fullImg.height),
        std::clamp<int>(static_cast<int>(std::ceil(x1 + pad)), 0, fullImg.width),
        std::clamp<int>(static_cast<int>(std::ceil(y1 + pad)), 0, fullImg.height),
    };
    const int origW = rectW(rc);
    const int origH = rectH(rc);
    if (origW < 2 || origH < 2) return;

    ImageBuffer patch = cropImage(fullImg, rc);
    if (patch.empty()) return;

    if (patch.width >= 64 && patch.height >= 64) {
        patch = downsampleHalfBGRA(patch);
        boxBlurBGRA(patch.pixels, patch.width, patch.height, std::max(2, radius / 2));
    } else {
        boxBlurBGRA(patch.pixels, patch.width, patch.height, radius);
    }

    float sx = static_cast<float>(origW) / static_cast<float>(patch.width);
    float sy = static_cast<float>(origH) / static_cast<float>(patch.height);
    strokePatchAlongPoints(rt, patch, static_cast<float>(rc.left), static_cast<float>(rc.top),
                           sx, sy, points, brushDiam, off);
}

void drawMagnifierCircle(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                         D2D1_POINT_2F start, D2D1_POINT_2F end,
                         uint32_t borderRgb, float zoom, D2D1_POINT_2F off) {
    if (fullImg.empty()) return;
    const float cx = (start.x + end.x) * 0.5f;
    const float cy = (start.y + end.y) * 0.5f;
    const float r = std::max(18.0f, std::max(std::abs(end.x - start.x), std::abs(end.y - start.y)) * 0.5f);
    const float z = std::clamp(zoom, 1.5f, 4.0f);
    const float dcx = cx + off.x;
    const float dcy = cy + off.y;

    // 柔和悬浮投影 + 白底（贴边越界时兜底）
    ComPtr<ID2D1SolidColorBrush> shBr, bgBr, whiteBr, borderBr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f), &shBr))) {
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dcx, dcy + 3.0f), r + 1.5f, r + 1.5f), shBr.Get());
    }
    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &bgBr))) {
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dcx, dcy), r, r), bgBr.Get());
    }

    // 截取圆心周围 [cx - r/z, cy - r/z] 的源像素块，按精确比例放大渲染进圆形裁剪区
    const float srcHalf = r / z;
    int sx0 = std::clamp(static_cast<int>(std::floor(cx - srcHalf)) - 1, 0, fullImg.width);
    int sy0 = std::clamp(static_cast<int>(std::floor(cy - srcHalf)) - 1, 0, fullImg.height);
    int sx1 = std::clamp(static_cast<int>(std::ceil(cx + srcHalf)) + 1, 0, fullImg.width);
    int sy1 = std::clamp(static_cast<int>(std::ceil(cy + srcHalf)) + 1, 0, fullImg.height);
    int sw = sx1 - sx0;
    int sh = sy1 - sy0;
    if (sw > 0 && sh > 0) {
        std::vector<uint8_t> patch(static_cast<size_t>(sw) * sh * 4);
        for (int y = 0; y < sh; ++y) {
            const uint8_t* srcRow = fullImg.pixels.data() +
                                    (static_cast<size_t>(sy0 + y) * fullImg.width + sx0) * 4;
            std::memcpy(patch.data() + static_cast<size_t>(y) * sw * 4, srcRow, static_cast<size_t>(sw) * 4);
        }
        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        ComPtr<ID2D1Bitmap> bmp;
        if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(sw), static_cast<UINT32>(sh)),
                                       patch.data(), static_cast<UINT32>(sw * 4), bp, &bmp))) {
            D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
                D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            ComPtr<ID2D1BitmapBrush> bmpBrush;
            if (SUCCEEDED(rt->CreateBitmapBrush(bmp.Get(), bbp, &bmpBrush))) {
                bmpBrush->SetTransform(
                    D2D1::Matrix3x2F::Scale(z, z) *
                    D2D1::Matrix3x2F::Translation(dcx - (cx - static_cast<float>(sx0)) * z,
                                                  dcy - (cy - static_cast<float>(sy0)) * z));
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dcx, dcy), r, r), bmpBrush.Get());
            }
        }
    }

    // 双层镜框描边：内白高光环 + 外主题色镜框
    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), &whiteBr))) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dcx, dcy), std::max(1.0f, r - 1.5f), std::max(1.0f, r - 1.5f)),
                        whiteBr.Get(), 1.6f);
    }
    if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(borderRgb, 1.0f), &borderBr))) {
        rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dcx, dcy), r, r), borderBr.Get(), 2.8f);
    }
}

void drawMagnifierRect(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                       D2D1_POINT_2F start, D2D1_POINT_2F end,
                       uint32_t borderRgb, float zoom, D2D1_POINT_2F off) {
    if (fullImg.empty()) return;
    D2D1_RECT_F norm = makeNormRectF(start, end);
    const float cx = (norm.left + norm.right) * 0.5f;
    const float cy = (norm.top + norm.bottom) * 0.5f;
    const float hw = std::max(16.0f, (norm.right - norm.left) * 0.5f);
    const float hh = std::max(14.0f, (norm.bottom - norm.top) * 0.5f);
    const float z = std::clamp(zoom, 1.5f, 4.0f);
    const float dcx = cx + off.x;
    const float dcy = cy + off.y;
    const D2D1_RECT_F dstRc = D2D1::RectF(dcx - hw, dcy - hh, dcx + hw, dcy + hh);
    const float corner = std::min(6.0f, std::min(hw, hh) * 0.35f);

    ComPtr<ID2D1SolidColorBrush> shBr, bgBr, whiteBr, borderBr;
    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f), &shBr))) {
        D2D1_RECT_F shRc = D2D1::RectF(dstRc.left - 1.5f, dstRc.top + 1.5f, dstRc.right + 1.5f, dstRc.bottom + 4.5f);
        rt->FillRoundedRectangle(D2D1::RoundedRect(shRc, corner + 1.5f, corner + 1.5f), shBr.Get());
    }
    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), &bgBr))) {
        rt->FillRoundedRectangle(D2D1::RoundedRect(dstRc, corner, corner), bgBr.Get());
    }

    const float srcHalfW = hw / z;
    const float srcHalfH = hh / z;
    int sx0 = std::clamp(static_cast<int>(std::floor(cx - srcHalfW)) - 1, 0, fullImg.width);
    int sy0 = std::clamp(static_cast<int>(std::floor(cy - srcHalfH)) - 1, 0, fullImg.height);
    int sx1 = std::clamp(static_cast<int>(std::ceil(cx + srcHalfW)) + 1, 0, fullImg.width);
    int sy1 = std::clamp(static_cast<int>(std::ceil(cy + srcHalfH)) + 1, 0, fullImg.height);
    int sw = sx1 - sx0;
    int sh = sy1 - sy0;
    if (sw > 0 && sh > 0) {
        std::vector<uint8_t> patch(static_cast<size_t>(sw) * sh * 4);
        for (int y = 0; y < sh; ++y) {
            const uint8_t* srcRow = fullImg.pixels.data() +
                                    (static_cast<size_t>(sy0 + y) * fullImg.width + sx0) * 4;
            std::memcpy(patch.data() + static_cast<size_t>(y) * sw * 4, srcRow, static_cast<size_t>(sw) * 4);
        }
        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        ComPtr<ID2D1Bitmap> bmp;
        if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(sw), static_cast<UINT32>(sh)),
                                       patch.data(), static_cast<UINT32>(sw * 4), bp, &bmp))) {
            D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
                D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            ComPtr<ID2D1BitmapBrush> bmpBrush;
            if (SUCCEEDED(rt->CreateBitmapBrush(bmp.Get(), bbp, &bmpBrush))) {
                bmpBrush->SetTransform(
                    D2D1::Matrix3x2F::Scale(z, z) *
                    D2D1::Matrix3x2F::Translation(dcx - (cx - static_cast<float>(sx0)) * z,
                                                  dcy - (cy - static_cast<float>(sy0)) * z));
                rt->FillRoundedRectangle(D2D1::RoundedRect(dstRc, corner, corner), bmpBrush.Get());
            }
        }
    }

    if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), &whiteBr))) {
        D2D1_RECT_F inRc = D2D1::RectF(dstRc.left + 1.5f, dstRc.top + 1.5f, dstRc.right - 1.5f, dstRc.bottom - 1.5f);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(inRc, std::max(1.0f, corner - 1.0f), std::max(1.0f, corner - 1.0f)),
                                 whiteBr.Get(), 1.6f);
    }
    if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(borderRgb, 1.0f), &borderBr))) {
        rt->DrawRoundedRectangle(D2D1::RoundedRect(dstRc, corner, corner), borderBr.Get(), 2.8f);
    }
}

} // namespace

void AnnotationDocument::clear() {
    items_.clear();
    undoStack_.clear();
    redoStack_.clear();
}

void AnnotationDocument::pushUndoSnapshot() {
    if (undoStack_.size() >= 60) {
        undoStack_.erase(undoStack_.begin());
    }
    undoStack_.push_back(items_);
    redoStack_.clear();
}

bool AnnotationDocument::undo() {
    if (undoStack_.empty()) return false;
    redoStack_.push_back(items_);
    items_ = std::move(undoStack_.back());
    undoStack_.pop_back();
    return true;
}

bool AnnotationDocument::redo() {
    if (redoStack_.empty()) return false;
    undoStack_.push_back(items_);
    items_ = std::move(redoStack_.back());
    redoStack_.pop_back();
    return true;
}

int AnnotationDocument::add(Annotation item) {
    items_.push_back(std::move(item));
    return static_cast<int>(items_.size()) - 1;
}

void AnnotationDocument::removeAt(int index) {
    if (index < 0 || index >= static_cast<int>(items_.size())) return;
    pushUndoSnapshot();
    items_.erase(items_.begin() + index);
}

void AnnotationDocument::moveAt(int index, float dx, float dy) {
    if (index < 0 || index >= static_cast<int>(items_.size())) return;
    auto& a = items_[index];
    a.start.x += dx; a.start.y += dy;
    a.end.x += dx;   a.end.y += dy;
    a.angleEnd.x += dx; a.angleEnd.y += dy;
    for (auto& pt : a.points) {
        pt.x += dx;
        pt.y += dy;
    }
    if (a.type == ToolType::SmartErase && !a.erasePatch.empty()) {
        int ix = static_cast<int>(std::lround(dx));
        int iy = static_cast<int>(std::lround(dy));
        OffsetRect(&a.eraseRect, ix, iy);
    }
}

void AnnotationDocument::bakeSmartErase(Annotation& item, const ImageBuffer& baseImg) const {
    if (item.type != ToolType::SmartErase || baseImg.empty()) return;
    item.erasePatch.reset();

    // 检查是否已有先前的 SmartErase 补丁：若有，先将其合入工作副本以支持连续多次无缝消除（跳过自身防止移动/重算自污染）
    bool hasPrior = false;
    for (const auto& existing : items_) {
        if (&existing != &item && existing.type == ToolType::SmartErase && !existing.erasePatch.empty()) {
            hasPrior = true;
            break;
        }
    }

    ImageBuffer tmpBuf;
    const ImageBuffer* srcImg = &baseImg;
    if (hasPrior) {
        tmpBuf = baseImg;
        for (const auto& existing : items_) {
            if (&existing == &item || existing.type != ToolType::SmartErase || existing.erasePatch.empty()) continue;
            const auto& p = existing.erasePatch;
            const RECT& er = existing.eraseRect;
            for (int y = 0; y < p.height; ++y) {
                int dy = er.top + y;
                if (dy < 0 || dy >= tmpBuf.height) continue;
                const uint8_t* sRow = p.pixels.data() + static_cast<size_t>(y) * p.stride();
                uint8_t* dRow = tmpBuf.pixels.data() + static_cast<size_t>(dy) * tmpBuf.stride();
                for (int x = 0; x < p.width; ++x) {
                    int dx = er.left + x;
                    if (dx < 0 || dx >= tmpBuf.width) continue;
                    uint8_t a = sRow[x * 4 + 3];
                    if (a == 0) continue;
                    if (a == 255) {
                        dRow[dx * 4 + 0] = sRow[x * 4 + 0];
                        dRow[dx * 4 + 1] = sRow[x * 4 + 1];
                        dRow[dx * 4 + 2] = sRow[x * 4 + 2];
                        dRow[dx * 4 + 3] = 255;
                    } else {
                        int invA = 255 - a;
                        dRow[dx * 4 + 0] = static_cast<uint8_t>(std::min(255, static_cast<int>(sRow[x * 4 + 0]) + (dRow[dx * 4 + 0] * invA + 127) / 255));
                        dRow[dx * 4 + 1] = static_cast<uint8_t>(std::min(255, static_cast<int>(sRow[x * 4 + 1]) + (dRow[dx * 4 + 1] * invA + 127) / 255));
                        dRow[dx * 4 + 2] = static_cast<uint8_t>(std::min(255, static_cast<int>(sRow[x * 4 + 2]) + (dRow[dx * 4 + 2] * invA + 127) / 255));
                        dRow[dx * 4 + 3] = 255;
                    }
                }
            }
        }
        srcImg = &tmpBuf;
    }

    if (!item.points.empty()) {
        computeSmartEraseStroke(*srcImg, item.points, maskBrushDiameter(item.strokeWidth),
                                item.erasePatch, item.eraseRect);
    } else {
        computeSmartEraseRect(*srcImg, makeNormRectF(item.start, item.end),
                              item.erasePatch, item.eraseRect);
    }
}

int AnnotationDocument::nextStepNumber() const {
    int maxNum = 0;
    for (const auto& a : items_) {
        if (a.type == ToolType::Step) maxNum = std::max(maxNum, a.stepNumber);
    }
    return maxNum + 1;
}

D2D1_RECT_F AnnotationDocument::boundsOf(const Annotation& a) const {
    switch (a.type) {
    case ToolType::Rect:
    case ToolType::Ellipse:
    case ToolType::Triangle:
    case ToolType::Mosaic:
    case ToolType::Blur:
    case ToolType::SmartErase:
        if (!a.points.empty()) {
            float rad = maskBrushDiameter(a.strokeWidth) * 0.5f;
            float x0 = a.points[0].x, x1 = x0, y0 = a.points[0].y, y1 = y0;
            for (const auto& p : a.points) {
                x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
                y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
            }
            return D2D1::RectF(x0 - rad, y0 - rad, x1 + rad, y1 + rad);
        }
        return makeNormRectF(a.start, a.end);
    case ToolType::Line:
    case ToolType::Arrow:
        return makeNormRectF(a.start, a.end);
    case ToolType::Distance: {
        D2D1_RECT_F r = makeNormRectF(a.start, a.end);
        float mx = (a.start.x + a.end.x) * 0.5f;
        float my = (a.start.y + a.end.y) * 0.5f;
        float pad = std::max(12.0f, a.strokeWidth * 2.0f + 8.0f);
        r.left   = std::min(r.left - pad,   mx - 34.0f);
        r.right  = std::max(r.right + pad,  mx + 34.0f);
        r.top    = std::min(r.top - pad,    my - 14.0f);
        r.bottom = std::max(r.bottom + pad, my + 14.0f);
        return r;
    }
    case ToolType::Angle: {
        float x0 = std::min({ a.start.x, a.end.x, a.angleEnd.x });
        float x1 = std::max({ a.start.x, a.end.x, a.angleEnd.x });
        float y0 = std::min({ a.start.y, a.end.y, a.angleEnd.y });
        float y1 = std::max({ a.start.y, a.end.y, a.angleEnd.y });
        float pad = std::max(14.0f, a.strokeWidth * 2.0f + 10.0f);
        return D2D1::RectF(x0 - pad, y0 - pad, x1 + pad, y1 + pad);
    }
    case ToolType::Magnifier: {
        if (a.magnifierRect) {
            D2D1_RECT_F norm = makeNormRectF(a.start, a.end);
            float cx = (norm.left + norm.right) * 0.5f;
            float cy = (norm.top + norm.bottom) * 0.5f;
            float hw = std::max(16.0f, (norm.right - norm.left) * 0.5f);
            float hh = std::max(14.0f, (norm.bottom - norm.top) * 0.5f);
            return D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh);
        }
        float cx = (a.start.x + a.end.x) * 0.5f;
        float cy = (a.start.y + a.end.y) * 0.5f;
        float r = std::max(18.0f, std::max(std::abs(a.end.x - a.start.x), std::abs(a.end.y - a.start.y)) * 0.5f);
        return D2D1::RectF(cx - r, cy - r, cx + r, cy + r);
    }
    case ToolType::Pen:
    case ToolType::Highlighter: {
        if (a.points.empty()) return makeNormRectF(a.start, a.end);
        float x0 = a.points[0].x, x1 = x0, y0 = a.points[0].y, y1 = y0;
        for (const auto& p : a.points) {
            x0 = std::min(x0, p.x); x1 = std::max(x1, p.x);
            y0 = std::min(y0, p.y); y1 = std::max(y1, p.y);
        }
        return D2D1::RectF(x0, y0, x1, y1);
    }
    case ToolType::Step: {
        float r = std::clamp(11.0f + a.strokeWidth * 1.15f, 12.0f, 34.0f);
        return D2D1::RectF(a.start.x - r, a.start.y - r, a.start.x + r, a.start.y + r);
    }
    case ToolType::Text: {
        auto sz = measureTextBounds(a.text, a.fontSize, a.bold, a.italic, a.fontFamily);
        return D2D1::RectF(a.start.x, a.start.y, a.start.x + sz.width, a.start.y + sz.height);
    }
    default:
        return D2D1::RectF(0, 0, 0, 0);
    }
}

int AnnotationDocument::hitTest(D2D1_POINT_2F pt) const {
    constexpr float kBaseTol = 6.0f;
    for (int i = static_cast<int>(items_.size()) - 1; i >= 0; --i) {
        const auto& a = items_[i];
        const float kTol = std::max(kBaseTol, a.strokeWidth * 0.5f + 5.0f);
        switch (a.type) {
        case ToolType::Rect: {
            auto r = makeNormRectF(a.start, a.end);
            bool inOuter = pt.x >= r.left - kTol && pt.x <= r.right + kTol &&
                           pt.y >= r.top - kTol && pt.y <= r.bottom + kTol;
            bool inInner = pt.x >= r.left + kTol && pt.x <= r.right - kTol &&
                           pt.y >= r.top + kTol && pt.y <= r.bottom - kTol;
            if (inOuter && !inInner) return i;
            break;
        }
        case ToolType::Ellipse: {
            auto r = makeNormRectF(a.start, a.end);
            float cx = (r.left + r.right) * 0.5f;
            float cy = (r.top + r.bottom) * 0.5f;
            float rx = std::max(1.0f, (r.right - r.left) * 0.5f);
            float ry = std::max(1.0f, (r.bottom - r.top) * 0.5f);
            float norm = std::hypot((pt.x - cx) / rx, (pt.y - cy) / ry);
            float tolNorm = kTol / std::min(rx, ry);
            if (std::abs(norm - 1.0f) <= std::max(0.14f, tolNorm)) return i;
            break;
        }
        case ToolType::Triangle: {
            auto r = makeNormRectF(a.start, a.end);
            D2D1_POINT_2F v0{ (r.left + r.right) * 0.5f, r.top };
            D2D1_POINT_2F v1{ r.left, r.bottom };
            D2D1_POINT_2F v2{ r.right, r.bottom };
            if (distPointToSegment(pt, v0, v1) <= kTol ||
                distPointToSegment(pt, v1, v2) <= kTol ||
                distPointToSegment(pt, v2, v0) <= kTol) {
                return i;
            }
            break;
        }
        case ToolType::Line:
        case ToolType::Arrow: {
            if (distPointToSegment(pt, a.start, a.end) <= std::max(kTol, a.strokeWidth + 4.0f)) return i;
            break;
        }
        case ToolType::Distance: {
            if (distPointToSegment(pt, a.start, a.end) <= std::max(kTol, a.strokeWidth + 6.0f)) return i;
            float len = std::hypot(a.end.x - a.start.x, a.end.y - a.start.y);
            std::wstring lbl = formatDistanceLabel(len, a.distUnit, a.distDecimals, a.distHasCustom, a.distCustomValue);
            D2D1_RECT_F tr = distanceLabelRect(a.start, a.end, a.strokeWidth, lbl, 1.0f);
            if (pt.x >= tr.left && pt.x <= tr.right && pt.y >= tr.top && pt.y <= tr.bottom) return i;
            break;
        }
        case ToolType::Angle: {
            const float atol = std::max(kTol, a.strokeWidth + 6.0f);
            if (distPointToSegment(pt, a.start, a.end) <= atol ||
                distPointToSegment(pt, a.start, a.angleEnd) <= atol) {
                return i;
            }
            // 圆弧及度数文字附近区域也可点选
            float len1 = std::hypot(a.end.x - a.start.x, a.end.y - a.start.y);
            float len2 = std::hypot(a.angleEnd.x - a.start.x, a.angleEnd.y - a.start.y);
            float arcR = std::min(std::clamp(std::min(len1, len2) * 0.28f, 16.0f, 46.0f),
                                  std::max(8.0f, std::min(len1, len2) * 0.65f));
            float dv = std::hypot(pt.x - a.start.x, pt.y - a.start.y);
            if (dv <= arcR + 28.0f && dv >= std::max(4.0f, arcR - 10.0f)) return i;
            break;
        }
        case ToolType::Pen:
        case ToolType::Highlighter: {
            float tol = a.type == ToolType::Highlighter ? std::max(8.0f, a.strokeWidth * 1.5f + 4.0f) : kTol;
            for (size_t k = 1; k < a.points.size(); ++k) {
                if (distPointToSegment(pt, a.points[k - 1], a.points[k]) <= tol) return i;
            }
            break;
        }
        case ToolType::Magnifier: {
            if (a.magnifierRect) {
                auto r = boundsOf(a);
                if (pt.x >= r.left - 4.0f && pt.x <= r.right + 4.0f &&
                    pt.y >= r.top - 4.0f && pt.y <= r.bottom + 4.0f) return i;
                break;
            }
            float cx = (a.start.x + a.end.x) * 0.5f;
            float cy = (a.start.y + a.end.y) * 0.5f;
            float r = std::max(18.0f, std::max(std::abs(a.end.x - a.start.x), std::abs(a.end.y - a.start.y)) * 0.5f);
            if (std::hypot(pt.x - cx, pt.y - cy) <= r + 4.0f) return i;
            break;
        }
        case ToolType::Mosaic:
        case ToolType::Blur:
        case ToolType::SmartErase: {
            if (!a.points.empty()) {
                float tol = maskBrushDiameter(a.strokeWidth) * 0.5f + 4.0f;
                if (a.points.size() == 1) {
                    if (std::hypot(pt.x - a.points[0].x, pt.y - a.points[0].y) <= tol) return i;
                } else {
                    for (size_t k = 1; k < a.points.size(); ++k) {
                        if (distPointToSegment(pt, a.points[k - 1], a.points[k]) <= tol) return i;
                    }
                }
                break;
            }
            auto r = boundsOf(a);
            if (pt.x >= r.left - 4 && pt.x <= r.right + 4 && pt.y >= r.top - 4 && pt.y <= r.bottom + 4) {
                return i;
            }
            break;
        }
        case ToolType::Step:
        case ToolType::Text: {
            auto r = boundsOf(a);
            if (pt.x >= r.left - 4 && pt.x <= r.right + 4 && pt.y >= r.top - 4 && pt.y <= r.bottom + 4) {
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

ComPtr<IDWriteTextLayout> AnnotationDocument::createTextLayout(const std::wstring& text, float fontSize,
                                                               bool bold, bool italic,
                                                               const std::wstring& fontFamily) {
    if (!gfx().init()) return nullptr;
    ComPtr<IDWriteTextFormat> fmt;
    DWRITE_FONT_WEIGHT weight = bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    DWRITE_FONT_STYLE style   = italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
    const wchar_t* fam = fontFamily.empty() ? L"Microsoft YaHei UI" : fontFamily.c_str();
    if (FAILED(gfx().dwrite->CreateTextFormat(fam, nullptr, weight, style,
                                              DWRITE_FONT_STRETCH_NORMAL, fontSize, L"zh-CN", &fmt))) {
        return nullptr;
    }
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(gfx().dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                              fmt.Get(), 4000.0f, 4000.0f, &layout))) {
        return nullptr;
    }
    return layout;
}

void AnnotationDocument::drawStyledText(ID2D1RenderTarget* rt, IDWriteTextLayout* layout,
                                        D2D1_POINT_2F pos, uint32_t colorRgb, bool outline,
                                        uint32_t outlineColorRgb, float outlineWidth) {
    if (!rt || !layout) return;
    ComPtr<ID2D1SolidColorBrush> textBr;
    if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(colorRgb), &textBr))) return;

    if (outline && outlineWidth > 0.1f) {
        ComPtr<ID2D1SolidColorBrush> outBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(outlineColorRgb, 0.98f), &outBr))) {
            // 多环圆周采样，1~12px 任意粗细的描边都圆润实心、无锯齿无空心缝隙
            constexpr float kTwoPi = 6.2831853f;
            float r = std::clamp(outlineWidth, 0.8f, 12.0f);
            int rings = std::clamp(static_cast<int>(std::ceil(r / 2.6f)), 1, 5);
            for (int ring = rings; ring >= 1; --ring) {
                float rr = r * (static_cast<float>(ring) / static_cast<float>(rings));
                int steps = (ring == rings) ? (r >= 6.0f ? 24 : 16) : 12;
                for (int i = 0; i < steps; ++i) {
                    float ang = kTwoPi * static_cast<float>(i) / static_cast<float>(steps);
                    rt->DrawTextLayout(D2D1::Point2F(pos.x + std::cos(ang) * rr, pos.y + std::sin(ang) * rr),
                                       layout, outBr.Get());
                }
            }
        }
    } else {
        ComPtr<ID2D1SolidColorBrush> shadowBr;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.42f), &shadowBr))) {
            rt->DrawTextLayout(D2D1::Point2F(pos.x + 1.2f, pos.y + 1.2f), layout, shadowBr.Get());
        }
    }
    rt->DrawTextLayout(pos, layout, textBr.Get());
}

void AnnotationDocument::drawTriangleShape(ID2D1RenderTarget* rt, D2D1_RECT_F normRc,
                                           uint32_t colorRgb, float strokeWidth) {
    if (!rt) return;
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(colorRgb, 0.98f), &br))) return;
    ComPtr<ID2D1StrokeStyle> style;
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &style);

    D2D1_POINT_2F v0{ (normRc.left + normRc.right) * 0.5f, normRc.top };
    D2D1_POINT_2F v1{ normRc.left, normRc.bottom };
    D2D1_POINT_2F v2{ normRc.right, normRc.bottom };
    ComPtr<ID2D1PathGeometry> geo;
    ComPtr<ID2D1GeometrySink> sink;
    if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
        sink->BeginFigure(v0, D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddLine(v1);
        sink->AddLine(v2);
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        sink->Close();
        rt->DrawGeometry(geo.Get(), br.Get(), strokeWidth, style.Get());
    }
}

namespace {

bool computeDistanceTextLayout(D2D1_POINT_2F p0, D2D1_POINT_2F p1, float strokeWidth,
                               const std::wstring& label, float dpiScale,
                               ComPtr<IDWriteTextLayout>& outLayout,
                               D2D1_POINT_2F& outPos, DWRITE_TEXT_METRICS& outMetrics,
                               bool* outCenteredOnLine = nullptr, float* outHalfGap = nullptr) {
    float dx = p1.x - p0.x;
    float dy = p1.y - p0.y;
    float len = std::hypot(dx, dy);
    if (len < 2.0f) return false;
    float ux = dx / len, uy = dy / len;
    float nx = -uy, ny = ux;
    float fontSize = std::clamp(13.5f * dpiScale + strokeWidth * 0.4f, 13.5f * dpiScale, 20.0f * dpiScale);
    outLayout = AnnotationDocument::createTextLayout(label, fontSize, false, false, L"Segoe UI");
    if (!outLayout) return false;
    outLayout->GetMetrics(&outMetrics);

    float mx = (p0.x + p1.x) * 0.5f;
    float my = (p0.y + p1.y) * 0.5f;
    float tw = outMetrics.widthIncludingTrailingWhitespace;
    float th = outMetrics.height;

    // 测距线穿过文字外框的半段留白长度（水平/垂直/任意斜线均精准留空）
    float hw = tw * 0.5f + 6.0f * dpiScale;
    float hh = th * 0.5f + 3.0f * dpiScale;
    float tx = (std::fabs(ux) > 1e-4f) ? (hw / std::fabs(ux)) : 1e9f;
    float ty = (std::fabs(uy) > 1e-4f) ? (hh / std::fabs(uy)) : 1e9f;
    float halfGap = std::min(tx, ty);

    const bool centered = (len * 0.5f > halfGap + 8.0f * dpiScale);
    if (outCenteredOnLine) *outCenteredOnLine = centered;
    if (outHalfGap) *outHalfGap = halfGap;

    if (centered) {
        outPos = D2D1::Point2F(mx - tw * 0.5f, my - th * 0.52f);
    } else {
        float ox = nx, oy = ny;
        if (oy > 0.0f) { ox = -ox; oy = -oy; }
        if (std::fabs(oy) < 0.25f) { ox = 0.0f; oy = -1.0f; }
        float gap = std::max(8.0f * dpiScale, strokeWidth * 1.4f + 5.0f * dpiScale);
        outPos = D2D1::Point2F(mx + ox * gap - tw * 0.5f, my + oy * gap - th * 0.65f);
    }
    return true;
}

} // namespace

void AnnotationDocument::drawDistanceMeasure(ID2D1RenderTarget* rt, D2D1_POINT_2F p0, D2D1_POINT_2F p1,
                                             uint32_t colorRgb, float strokeWidth,
                                             DistanceUnit unit, int decimals,
                                             bool hasCustom, double customValue, float dpiScale,
                                             const DistanceInlineEditDraw* inlineEdit) {
    if (!rt) return;
    float dx = p1.x - p0.x;
    float dy = p1.y - p0.y;
    float len = std::hypot(dx, dy);
    if (len < 2.0f) return;

    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(colorRgb, 0.98f), &br))) return;
    ComPtr<ID2D1StrokeStyle> style;
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &style);

    float ux = dx / len, uy = dy / len;
    float nx = -uy, ny = ux;
    float tickHalf = std::clamp(strokeWidth * 1.5f + 5.5f * dpiScale, 7.0f * dpiScale, 15.0f * dpiScale);

    const bool isInline = (inlineEdit && inlineEdit->editBuf);
    std::wstring label = isInline
        ? (*inlineEdit->editBuf + L" " + distanceUnitLabel(unit))
        : formatDistanceLabel(len, unit, decimals, hasCustom, customValue);

    ComPtr<IDWriteTextLayout> layout;
    D2D1_POINT_2F textPos{};
    DWRITE_TEXT_METRICS tm{};
    bool centeredOnLine = false;
    float halfGap = 0.0f;
    const bool hasText = computeDistanceTextLayout(
        p0, p1, strokeWidth, label, dpiScale, layout, textPos, tm, &centeredOnLine, &halfGap);

    // 主测距线：文字居中在线上时，线条在文字两侧优雅断开留白（参考 Snow Shot 极简工程风）
    if (hasText && centeredOnLine) {
        float mx = (p0.x + p1.x) * 0.5f;
        float my = (p0.y + p1.y) * 0.5f;
        D2D1_POINT_2F gap0{ mx - ux * halfGap, my - uy * halfGap };
        D2D1_POINT_2F gap1{ mx + ux * halfGap, my + uy * halfGap };
        rt->DrawLine(p0, gap0, br.Get(), strokeWidth, style.Get());
        rt->DrawLine(gap1, p1, br.Get(), strokeWidth, style.Get());
    } else {
        rt->DrawLine(p0, p1, br.Get(), strokeWidth, style.Get());
    }

    // 两端垂直标尺端帽
    rt->DrawLine(D2D1::Point2F(p0.x + nx * tickHalf, p0.y + ny * tickHalf),
                 D2D1::Point2F(p0.x - nx * tickHalf, p0.y - ny * tickHalf), br.Get(), strokeWidth, style.Get());
    rt->DrawLine(D2D1::Point2F(p1.x + nx * tickHalf, p1.y + ny * tickHalf),
                 D2D1::Point2F(p1.x - nx * tickHalf, p1.y - ny * tickHalf), br.Get(), strokeWidth, style.Get());

    // 纯净无描边高清数字+单位（编辑态与文字工具保持 100% 同款：蓝色虚线框 + 任意选区高亮 + 清晰竖线光标）
    if (hasText && layout) {
        if (isInline && inlineEdit->showFrame) {
            D2D1_RECT_F frame = D2D1::RectF(
                textPos.x - 5.0f * dpiScale, textPos.y - 3.0f * dpiScale,
                textPos.x + tm.widthIncludingTrailingWhitespace + 6.0f * dpiScale,
                textPos.y + tm.height + 3.0f * dpiScale);
            ComPtr<ID2D1SolidColorBrush> frameBr;
            ComPtr<ID2D1StrokeStyle> dashStyle;
            D2D1_STROKE_STYLE_PROPERTIES dsp = D2D1::StrokeStyleProperties();
            dsp.dashStyle = D2D1_DASH_STYLE_DASH;
            gfx().d2d->CreateStrokeStyle(dsp, nullptr, 0, &dashStyle);
            if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(0x38BDF8, 0.90f), &frameBr))) {
                rt->DrawRectangle(frame, frameBr.Get(), 1.2f * dpiScale, dashStyle.Get());
            }
        }

        if (isInline && !inlineEdit->editBuf->empty()) {
            const size_t numLen = inlineEdit->editBuf->size();
            const size_t s0 = std::min(std::min(inlineEdit->anchorPos, inlineEdit->caretPos), numLen);
            const size_t s1 = std::min(std::max(inlineEdit->anchorPos, inlineEdit->caretPos), numLen);
            if (s1 > s0) {
                DWRITE_HIT_TEST_METRICS htm[8]{};
                UINT32 cnt = 0;
                HRESULT hr = layout->HitTestTextRange(
                    static_cast<UINT32>(s0), static_cast<UINT32>(s1 - s0),
                    textPos.x, textPos.y, htm, ARRAYSIZE(htm), &cnt);
                if (SUCCEEDED(hr) && cnt > 0) {
                    ComPtr<ID2D1SolidColorBrush> selBr;
                    if (SUCCEEDED(rt->CreateSolidColorBrush(colorFromRGB(0x38BDF8, 0.38f), &selBr))) {
                        for (UINT32 i = 0; i < cnt; ++i) {
                            rt->FillRectangle(D2D1::RectF(htm[i].left, htm[i].top,
                                                          htm[i].left + htm[i].width,
                                                          htm[i].top + htm[i].height),
                                              selBr.Get());
                        }
                    }
                }
            }
        }

        rt->DrawTextLayout(textPos, layout.Get(), br.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);

        // 与文字工具同款平滑闪烁竖线光标
        if (isInline && inlineEdit->caretVisible) {
            const size_t numLen = inlineEdit->editBuf->size();
            const size_t caretIdx = std::min(inlineEdit->caretPos, numLen);
            float cx = 0.0f, cy = 0.0f;
            DWRITE_HIT_TEST_METRICS htm{};
            if (SUCCEEDED(layout->HitTestTextPosition(static_cast<UINT32>(caretIdx), FALSE, &cx, &cy, &htm))) {
                float x = textPos.x + cx;
                float lh = std::max(12.0f * dpiScale, htm.height);
                float cw = std::max(1.5f, 1.8f * dpiScale);
                rt->DrawLine(D2D1::Point2F(x, textPos.y + cy + 1.0f),
                             D2D1::Point2F(x, textPos.y + cy + lh - 1.0f),
                             br.Get(), cw);
            }
        }
    }
}

D2D1_RECT_F AnnotationDocument::distanceLabelRect(D2D1_POINT_2F p0, D2D1_POINT_2F p1, float strokeWidth,
                                                  const std::wstring& labelText, float dpiScale) {
    ComPtr<IDWriteTextLayout> layout;
    D2D1_POINT_2F textPos{};
    DWRITE_TEXT_METRICS tm{};
    if (!computeDistanceTextLayout(p0, p1, strokeWidth, labelText, dpiScale, layout, textPos, tm)) {
        return D2D1::RectF(0, 0, 0, 0);
    }
    float pad = 6.0f * dpiScale;
    return D2D1::RectF(textPos.x - pad, textPos.y - pad,
                       textPos.x + tm.widthIncludingTrailingWhitespace + pad,
                       textPos.y + tm.height + pad);
}

size_t AnnotationDocument::hitTestDistanceInlineCaret(D2D1_POINT_2F p0, D2D1_POINT_2F p1, float strokeWidth,
                                                      DistanceUnit unit, const std::wstring& editBuf,
                                                      D2D1_POINT_2F clickPt, float dpiScale) {
    std::wstring label = editBuf + L" " + distanceUnitLabel(unit);
    ComPtr<IDWriteTextLayout> layout;
    D2D1_POINT_2F textPos{};
    DWRITE_TEXT_METRICS tm{};
    if (!computeDistanceTextLayout(p0, p1, strokeWidth, label, dpiScale, layout, textPos, tm)) {
        return editBuf.size();
    }
    BOOL isTrailing = FALSE, isInside = FALSE;
    DWRITE_HIT_TEST_METRICS htm{};
    if (FAILED(layout->HitTestPoint(clickPt.x - textPos.x, clickPt.y - textPos.y, &isTrailing, &isInside, &htm))) {
        return editBuf.size();
    }
    size_t pos = htm.textPosition + (isTrailing ? htm.length : 0);
    return std::min(pos, editBuf.size());
}

double computeAngleMeasureRadians(D2D1_POINT_2F vertex, D2D1_POINT_2F arm1, D2D1_POINT_2F arm2, AngleRange rangeMode) {
    constexpr double kPi = 3.14159265358979323846;
    double a1 = std::atan2(static_cast<double>(arm1.y - vertex.y), static_cast<double>(arm1.x - vertex.x));
    double a2 = std::atan2(static_cast<double>(arm2.y - vertex.y), static_cast<double>(arm2.x - vertex.x));
    // 屏幕坐标 Y 向下，视觉逆时针方向对应 atan2 角度递减（a1 - a2）
    double ccw = std::fmod(a1 - a2, 2.0 * kPi);
    if (ccw < 0.0) ccw += 2.0 * kPi;
    if (rangeMode == AngleRange::Deg360) {
        return ccw;
    }
    return std::min(ccw, 2.0 * kPi - ccw);
}

std::wstring formatAngleLabel(double radians, AngleUnit unit, int decimals) {
    constexpr double kPi = 3.14159265358979323846;
    int dec = std::clamp(decimals, 0, 3);
    wchar_t buf[64]{};
    if (unit == AngleUnit::Radian) {
        swprintf_s(buf, L"%.*f rad", dec, radians);
    } else {
        double deg = radians * 180.0 / kPi;
        swprintf_s(buf, L"%.*f°", dec, deg);
    }
    return buf;
}

void AnnotationDocument::drawAngleMeasure(ID2D1RenderTarget* rt, D2D1_POINT_2F vertex,
                                          D2D1_POINT_2F arm1, D2D1_POINT_2F arm2,
                                          bool hasSecondArm, uint32_t colorRgb, float strokeWidth,
                                          AngleRange rangeMode, AngleUnit unit,
                                          int decimals, float dpiScale) {
    if (!rt) return;
    constexpr double kPi = 3.14159265358979323846;
    float len1 = std::hypot(arm1.x - vertex.x, arm1.y - vertex.y);
    if (len1 < 2.0f) return;

    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(colorRgb, 0.98f), &br))) return;
    ComPtr<ID2D1StrokeStyle> style;
    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &style);

    // 第一条边
    rt->DrawLine(vertex, arm1, br.Get(), strokeWidth, style.Get());

    if (!hasSecondArm) {
        // 两步绘制第 1 步：标出顶点圆点，提示松手后移动张开第二条边
        float vr = std::max(3.2f * dpiScale, strokeWidth * 0.9f);
        rt->FillEllipse(D2D1::Ellipse(vertex, vr, vr), br.Get());
        return;
    }

    float len2 = std::hypot(arm2.x - vertex.x, arm2.y - vertex.y);
    if (len2 < 2.0f) return;

    // 第二条边
    rt->DrawLine(vertex, arm2, br.Get(), strokeWidth, style.Get());

    double a1 = std::atan2(static_cast<double>(arm1.y - vertex.y), static_cast<double>(arm1.x - vertex.x));
    double a2 = std::atan2(static_cast<double>(arm2.y - vertex.y), static_cast<double>(arm2.x - vertex.x));
    double ccw = std::fmod(a1 - a2, 2.0 * kPi);
    if (ccw < 0.0) ccw += 2.0 * kPi;

    bool sweepCCW = true;
    double sweep = ccw;
    if (rangeMode == AngleRange::Deg180 && ccw > kPi) {
        sweepCCW = false;
        sweep = 2.0 * kPi - ccw;
    }
    double midAng = sweepCCW ? (a1 - sweep * 0.5) : (a1 + sweep * 0.5);

    float minLen = std::min(len1, len2);
    float arcR = std::min(std::clamp(minLen * 0.28f, 16.0f * dpiScale, 46.0f * dpiScale),
                          std::max(6.0f * dpiScale, minLen * 0.65f));

    // 角度圆弧（细于主射线，柔和精致）
    if (sweep > 1e-3 && sweep < 2.0 * kPi - 1e-3 && arcR >= 4.0f) {
        D2D1_POINT_2F arcStart{
            vertex.x + static_cast<float>(std::cos(a1)) * arcR,
            vertex.y + static_cast<float>(std::sin(a1)) * arcR
        };
        D2D1_POINT_2F arcEnd{
            vertex.x + static_cast<float>(std::cos(a2)) * arcR,
            vertex.y + static_cast<float>(std::sin(a2)) * arcR
        };
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
            sink->BeginFigure(arcStart, D2D1_FIGURE_BEGIN_HOLLOW);
            D2D1_ARC_SEGMENT seg = D2D1::ArcSegment(
                arcEnd,
                D2D1::SizeF(arcR, arcR),
                0.0f,
                sweepCCW ? D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE : D2D1_SWEEP_DIRECTION_CLOCKWISE,
                (sweep > kPi) ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL);
            sink->AddArc(seg);
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->Close();
            float arcW = std::max(1.2f * dpiScale, strokeWidth * 0.68f);
            rt->DrawGeometry(geo.Get(), br.Get(), arcW, style.Get());
        }
    }

    // 纯净无白描边高清角度数值，放在圆弧角平分线外侧不压线的位置
    std::wstring label = formatAngleLabel(sweep, unit, decimals);
    float fontSize = std::clamp(13.5f * dpiScale + strokeWidth * 0.4f, 13.5f * dpiScale, 20.0f * dpiScale);
    if (auto layout = createTextLayout(label, fontSize, false, false, L"Segoe UI")) {
        DWRITE_TEXT_METRICS tm{};
        layout->GetMetrics(&tm);
        float tw = tm.widthIncludingTrailingWhitespace;
        float th = tm.height;
        float labelR = arcR + std::max(14.0f * dpiScale, std::hypot(tw * 0.5f, th * 0.5f) * 0.82f + 4.0f * dpiScale);
        D2D1_POINT_2F pos{
            vertex.x + static_cast<float>(std::cos(midAng)) * labelR - tw * 0.5f,
            vertex.y + static_cast<float>(std::sin(midAng)) * labelR - th * 0.5f
        };
        rt->DrawTextLayout(pos, layout.Get(), br.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
    }
}

void AnnotationDocument::drawWatermarkTiled(ID2D1RenderTarget* rt, D2D1_RECT_F targetRect,
                                            const std::wstring& text, const std::wstring& fontFamily,
                                            float fontSize, uint32_t colorRgb,
                                            float angleDeg, float opacity, float dpiScale) {
    if (!rt || text.empty()) return;
    const float w = targetRect.right - targetRect.left;
    const float h = targetRect.bottom - targetRect.top;
    if (w < 4.0f || h < 4.0f) return;

    const float fs = std::clamp(fontSize, 10.0f, 120.0f) * dpiScale;
    const std::wstring fam = fontFamily.empty() ? L"Microsoft YaHei UI" : fontFamily;
    auto layout = createTextLayout(text, fs, false, false, fam);
    if (!layout) return;

    DWRITE_TEXT_METRICS tm{};
    layout->GetMetrics(&tm);
    const float tw = std::max(12.0f * dpiScale, tm.widthIncludingTrailingWhitespace);
    const float th = std::max(12.0f * dpiScale, tm.height);

    const float alpha = std::clamp(opacity, 0.05f, 1.0f);
    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(colorRgb, alpha), &br))) return;

    // 交错砖墙式平铺间距（根据文字宽高自适应，视觉透气不拥挤）
    const float stepX = std::max(tw + 64.0f * dpiScale, 120.0f * dpiScale);
    const float stepY = std::max(th + 56.0f * dpiScale, 92.0f * dpiScale);
    const float cx = (targetRect.left + targetRect.right) * 0.5f;
    const float cy = (targetRect.top + targetRect.bottom) * 0.5f;
    const float diag = std::hypot(w, h) * 0.5f + std::max(stepX, stepY);

    rt->PushAxisAlignedClip(targetRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    D2D1_MATRIX_3X2_F oldXf{};
    rt->GetTransform(&oldXf);
    rt->SetTransform(D2D1::Matrix3x2F::Rotation(angleDeg, D2D1::Point2F(cx, cy)) * oldXf);

    const int ny = std::min(60, static_cast<int>(std::ceil(diag / stepY)) + 1);
    const int nx = std::min(60, static_cast<int>(std::ceil(diag / stepX)) + 1);
    for (int row = -ny; row <= ny; ++row) {
        const float y = cy + row * stepY - th * 0.5f;
        const float stagger = (row & 1) ? (stepX * 0.5f) : 0.0f;
        for (int col = -nx; col <= nx; ++col) {
            const float x = cx + col * stepX + stagger - tw * 0.5f;
            rt->DrawTextLayout(D2D1::Point2F(x, y), layout.Get(), br.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }

    rt->SetTransform(oldXf);
    rt->PopAxisAlignedClip();
}

void AnnotationDocument::drawItem(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                                  const Annotation& a, bool selected, D2D1_POINT_2F off) {
    ComPtr<ID2D1SolidColorBrush> brush;
    float alpha = (a.type == ToolType::Highlighter) ? 0.36f : 1.0f;
    if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(a.colorRgb, alpha), &brush))) return;

    auto P = [&](D2D1_POINT_2F p) { return D2D1::Point2F(p.x + off.x, p.y + off.y); };

    switch (a.type) {
    case ToolType::Rect: {
        auto r = makeNormRectF(P(a.start), P(a.end));
        rt->DrawRectangle(r, brush.Get(), a.strokeWidth);
        break;
    }
    case ToolType::Ellipse: {
        auto r = makeNormRectF(P(a.start), P(a.end));
        D2D1_ELLIPSE e = D2D1::Ellipse(
            D2D1::Point2F((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f),
            (r.right - r.left) * 0.5f, (r.bottom - r.top) * 0.5f);
        rt->DrawEllipse(e, brush.Get(), a.strokeWidth);
        break;
    }
    case ToolType::Triangle: {
        drawTriangleShape(rt, makeNormRectF(P(a.start), P(a.end)), a.colorRgb, a.strokeWidth);
        break;
    }
    case ToolType::Distance: {
        drawDistanceMeasure(rt, P(a.start), P(a.end), a.colorRgb, a.strokeWidth,
                            a.distUnit, a.distDecimals, a.distHasCustom, a.distCustomValue, 1.0f);
        break;
    }
    case ToolType::Angle: {
        drawAngleMeasure(rt, P(a.start), P(a.end), P(a.angleEnd), true,
                         a.colorRgb, a.strokeWidth, a.angleRange, a.angleUnit, a.angleDecimals, 1.0f);
        break;
    }
    case ToolType::Line: {
        ComPtr<ID2D1StrokeStyle> style;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &style);
        rt->DrawLine(P(a.start), P(a.end), brush.Get(), a.strokeWidth, style.Get());
        break;
    }
    case ToolType::Arrow: {
        auto p0 = P(a.start);
        auto p1 = P(a.end);
        float dx = p1.x - p0.x;
        float dy = p1.y - p0.y;
        float len = std::hypot(dx, dy);
        if (len < 2.0f) break;
        float ux = dx / len, uy = dy / len;
        float px = -uy, py = ux;

        float headLen = std::clamp(a.strokeWidth * 5.2f + 8.0f, 14.0f, std::min(38.0f, len * 0.65f));
        float headW   = headLen * 0.42f;
        float tailW   = a.strokeWidth * 0.55f;

        D2D1_POINT_2F base{ p1.x - ux * headLen, p1.y - uy * headLen };
        D2D1_POINT_2F neckL{ base.x + px * (a.strokeWidth * 0.85f), base.y + py * (a.strokeWidth * 0.85f) };
        D2D1_POINT_2F neckR{ base.x - px * (a.strokeWidth * 0.85f), base.y - py * (a.strokeWidth * 0.85f) };
        D2D1_POINT_2F wingL{ base.x + px * headW, base.y + py * headW };
        D2D1_POINT_2F wingR{ base.x - px * headW, base.y - py * headW };
        D2D1_POINT_2F tailL{ p0.x + px * tailW, p0.y + py * tailW };
        D2D1_POINT_2F tailR{ p0.x - px * tailW, p0.y - py * tailW };

        ComPtr<ID2D1PathGeometry> geo;
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink))) {
                sink->BeginFigure(p1, D2D1_FIGURE_BEGIN_FILLED);
                D2D1_POINT_2F pts[6] = { wingL, neckL, tailL, tailR, neckR, wingR };
                sink->AddLines(pts, 6);
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                rt->FillGeometry(geo.Get(), brush.Get());
            }
        }
        break;
    }
    case ToolType::Pen:
    case ToolType::Highlighter: {
        if (a.points.size() < 2) break;
        ComPtr<ID2D1PathGeometry> geo;
        ComPtr<ID2D1StrokeStyle> style;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &style);
        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(geo->Open(&sink))) {
                sink->BeginFigure(P(a.points[0]), D2D1_FIGURE_BEGIN_HOLLOW);
                for (size_t i = 1; i < a.points.size(); ++i) {
                    sink->AddLine(P(a.points[i]));
                }
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                float w = (a.type == ToolType::Highlighter) ? (a.strokeWidth * 4.5f + 6.0f) : a.strokeWidth;
                rt->DrawGeometry(geo.Get(), brush.Get(), w, style.Get());
            }
        }
        break;
    }
    case ToolType::Mosaic: {
        if (!a.points.empty()) {
            drawMosaicStroke(rt, fullImg, a.points, a.strokeWidth, off);
        } else {
            drawMosaicRect(rt, fullImg, makeNormRectF(a.start, a.end), a.strokeWidth, off);
        }
        break;
    }
    case ToolType::Blur: {
        if (!a.points.empty()) {
            drawBlurStroke(rt, fullImg, a.points, a.strokeWidth, off);
        } else {
            drawBlurRect(rt, fullImg, makeNormRectF(a.start, a.end), a.strokeWidth, off);
        }
        break;
    }
    case ToolType::SmartErase: {
        if (!a.erasePatch.empty()) {
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
            ComPtr<ID2D1Bitmap> bmp;
            if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(a.erasePatch.width, a.erasePatch.height),
                                           a.erasePatch.pixels.data(),
                                           static_cast<UINT32>(a.erasePatch.stride()), bp, &bmp))) {
                D2D1_RECT_F dst = D2D1::RectF(
                    static_cast<float>(a.eraseRect.left) + off.x,
                    static_cast<float>(a.eraseRect.top) + off.y,
                    static_cast<float>(a.eraseRect.right) + off.x,
                    static_cast<float>(a.eraseRect.bottom) + off.y);
                rt->DrawBitmap(bmp.Get(), dst, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            }
        } else {
            // 拖拽/涂抹过程中的实时交互预览（青蓝柔和提示区域，松手瞬间执行内容识别填充）
            ComPtr<ID2D1SolidColorBrush> prevFill, prevStroke;
            rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.28f), &prevFill);
            rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.92f), &prevStroke);
            if (!a.points.empty()) {
                float dia = maskBrushDiameter(a.strokeWidth);
                if (a.points.size() == 1) {
                    rt->FillEllipse(D2D1::Ellipse(P(a.points[0]), dia * 0.5f, dia * 0.5f), prevFill.Get());
                } else {
                    ComPtr<ID2D1PathGeometry> geo;
                    ComPtr<ID2D1GeometrySink> sink;
                    ComPtr<ID2D1StrokeStyle> st;
                    D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
                        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
                    if (SUCCEEDED(gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st)) &&
                        SUCCEEDED(gfx().d2d->CreatePathGeometry(&geo)) &&
                        SUCCEEDED(geo->Open(&sink))) {
                        sink->BeginFigure(P(a.points[0]), D2D1_FIGURE_BEGIN_HOLLOW);
                        for (size_t i = 1; i < a.points.size(); ++i) sink->AddLine(P(a.points[i]));
                        sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        sink->Close();
                        rt->DrawGeometry(geo.Get(), prevFill.Get(), dia, st.Get());
                    }
                }
            } else {
                D2D1_RECT_F r = makeNormRectF(P(a.start), P(a.end));
                rt->FillRectangle(r, prevFill.Get());
                ComPtr<ID2D1StrokeStyle> dash;
                float dashes[2] = { 4.0f, 3.0f };
                D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
                    D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                    D2D1_LINE_JOIN_MITER, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f);
                if (SUCCEEDED(gfx().d2d->CreateStrokeStyle(sp, dashes, 2, &dash))) {
                    rt->DrawRectangle(r, prevStroke.Get(), 1.5f, dash.Get());
                } else {
                    rt->DrawRectangle(r, prevStroke.Get(), 1.5f);
                }
            }
        }
        break;
    }
    case ToolType::Magnifier: {
        if (a.magnifierRect) {
            drawMagnifierRect(rt, fullImg, a.start, a.end, a.colorRgb, a.zoom, off);
        } else {
            drawMagnifierCircle(rt, fullImg, a.start, a.end, a.colorRgb, a.zoom, off);
        }
        break;
    }
    case ToolType::Step: {
        float r = std::clamp(11.0f + a.strokeWidth * 1.15f, 12.0f, 34.0f);
        D2D1_POINT_2F c = P(a.start);
        ComPtr<ID2D1SolidColorBrush> whiteBrush;
        rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &whiteBrush);
        rt->FillEllipse(D2D1::Ellipse(c, r, r), brush.Get());
        rt->DrawEllipse(D2D1::Ellipse(c, r, r), whiteBrush.Get(), 2.0f);

        std::wstring num = std::to_wstring(a.stepNumber);
        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     r * 1.05f, L"en-US", &fmt))) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            rt->DrawTextW(num.c_str(), static_cast<UINT32>(num.size()), fmt.Get(),
                          D2D1::RectF(c.x - r, c.y - r, c.x + r, c.y + r), whiteBrush.Get());
        }
        break;
    }
    case ToolType::Text: {
        if (a.text.empty()) break;
        auto layout = createTextLayout(a.text, a.fontSize, a.bold, a.italic, a.fontFamily);
        if (layout) {
            drawStyledText(rt, layout.Get(), P(a.start), a.colorRgb, a.outline, a.outlineColorRgb, a.outlineWidth);
        }
        break;
    }
    default:
        break;
    }

    // 选中态虚线高亮框
    if (selected) {
        AnnotationDocument tmp;
        auto b = tmp.boundsOf(a);
        b.left += off.x - 4.0f;  b.top += off.y - 4.0f;
        b.right += off.x + 4.0f; b.bottom += off.y + 4.0f;
        ComPtr<ID2D1SolidColorBrush> selBrush;
        ComPtr<ID2D1StrokeStyle> dashStyle;
        D2D1_STROKE_STYLE_PROPERTIES dsp = D2D1::StrokeStyleProperties();
        dsp.dashStyle = D2D1_DASH_STYLE_DASH;
        gfx().d2d->CreateStrokeStyle(dsp, nullptr, 0, &dashStyle);
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.95f), &selBrush))) {
            if (a.type == ToolType::Angle) {
                ComPtr<ID2D1SolidColorBrush> whiteBr;
                rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &whiteBr);
                for (D2D1_POINT_2F hp : { P(a.start), P(a.end), P(a.angleEnd) }) {
                    D2D1_ELLIPSE hdl = D2D1::Ellipse(hp, 5.0f, 5.0f);
                    rt->FillEllipse(hdl, whiteBr.Get());
                    rt->DrawEllipse(hdl, selBrush.Get(), 1.8f);
                }
            } else {
                rt->DrawRectangle(b, selBrush.Get(), 1.5f, dashStyle.Get());
            }
            // 文字标注选中时在右下角绘制缩放圆点手柄（支持直接拉大拉小）
            if (a.type == ToolType::Text) {
                ComPtr<ID2D1SolidColorBrush> whiteBr;
                rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &whiteBr);
                D2D1_ELLIPSE hdl = D2D1::Ellipse(D2D1::Point2F(b.right, b.bottom), 5.0f, 5.0f);
                rt->FillEllipse(hdl, whiteBr.Get());
                rt->DrawEllipse(hdl, selBrush.Get(), 1.8f);
            }
        }
    }
}

ImageBuffer AnnotationDocument::compose(const ImageBuffer& fullImg, const RECT& selRect) const {
    ImageBuffer base = cropImage(fullImg, selRect);
    if (base.empty() || items_.empty() || !gfx().init()) return base;

    ComPtr<IWICBitmap> wicBmp;
    if (FAILED(gfx().wic->CreateBitmap(static_cast<UINT>(base.width), static_cast<UINT>(base.height),
                                       GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wicBmp))) {
        return base;
    }

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(gfx().d2d->CreateWicBitmapRenderTarget(wicBmp.Get(), props, &rt))) {
        return base;
    }

    D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    ComPtr<ID2D1Bitmap> d2dBase;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(base.width, base.height),
                                base.pixels.data(), static_cast<UINT32>(base.stride()), bmpProps, &d2dBase))) {
        return base;
    }

    D2D1_POINT_2F off{ -static_cast<float>(selRect.left), -static_cast<float>(selRect.top) };
    rt->BeginDraw();
    rt->DrawBitmap(d2dBase.Get(), D2D1::RectF(0, 0, static_cast<float>(base.width), static_cast<float>(base.height)));
    for (const auto& item : items_) {
        if (item.type == ToolType::Watermark) {
            drawWatermarkTiled(rt.Get(), D2D1::RectF(0, 0, static_cast<float>(base.width), static_cast<float>(base.height)),
                               item.text, item.fontFamily, item.fontSize, item.colorRgb,
                               item.watermarkAngle, item.watermarkOpacity, 1.0f);
        } else {
            drawItem(rt.Get(), fullImg, item, false, off);
        }
    }
    if (FAILED(rt->EndDraw())) return base;

    ImageBuffer result;
    result.width = base.width;
    result.height = base.height;
    result.pixels.resize(static_cast<size_t>(base.width) * base.height * 4);
    WICRect lockRect{ 0, 0, base.width, base.height };
    if (SUCCEEDED(wicBmp->CopyPixels(&lockRect, static_cast<UINT>(result.stride()),
                                     static_cast<UINT>(result.pixels.size()), result.pixels.data()))) {
        // 确保导出图 Alpha 为 255（截图底图完全不透明）
        for (size_t i = 3; i < result.pixels.size(); i += 4) result.pixels[i] = 255;
        return result;
    }
    return base;
}

ImageBuffer AnnotationDocument::compose(const ImageBuffer& fullImg, const SelectionRegion& region) const {
    if (fullImg.empty() || region.empty()) return {};
    if (!region.isMulti()) {
        return compose(fullImg, region.boundingRect());
    }

    const RECT imgClamp{ 0, 0, fullImg.width, fullImg.height };
    const auto plan = region.buildCompactionPlan(imgClamp, 0);
    const RECT bounds = plan.sourceBounds;
    const int sw = rectW(bounds);
    const int sh = rectH(bounds);
    if (sw <= 0 || sh <= 0 || plan.outputWidth <= 0 || plan.outputHeight <= 0) return {};

    std::vector<uint8_t> srcMask;
    if (!region.buildPixelMask(bounds, srcMask)) return {};

    // 阶段 1：在原始多选区外接盒内合成底图 + 非水印普通标注（确保标注精准贴在各自子区域原位置）
    ImageBuffer srcCanvas;
    srcCanvas.width = sw;
    srcCanvas.height = sh;
    srcCanvas.pixels.assign(static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4, 0);
    for (int y = 0; y < sh; ++y) {
        const uint8_t* mRow = srcMask.data() + static_cast<size_t>(y) * sw;
        const uint8_t* sRow = fullImg.pixels.data() + (static_cast<size_t>(bounds.top + y) * fullImg.width + bounds.left) * 4;
        uint8_t* dRow = srcCanvas.pixels.data() + static_cast<size_t>(y) * sw * 4;
        for (int x = 0; x < sw; ++x) {
            if (mRow[x]) {
                dRow[x * 4 + 0] = sRow[x * 4 + 0];
                dRow[x * 4 + 1] = sRow[x * 4 + 1];
                dRow[x * 4 + 2] = sRow[x * 4 + 2];
                dRow[x * 4 + 3] = 255;
            }
        }
    }

    bool hasNormalItems = false;
    bool hasWatermark = false;
    for (const auto& item : items_) {
        if (item.type == ToolType::Watermark) hasWatermark = true;
        else hasNormalItems = true;
    }

    if (hasNormalItems && gfx().init()) {
        ComPtr<IWICBitmap> wicBmp;
        if (SUCCEEDED(gfx().wic->CreateBitmap(static_cast<UINT>(sw), static_cast<UINT>(sh),
                                              GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wicBmp))) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            ComPtr<ID2D1RenderTarget> rt;
            if (SUCCEEDED(gfx().d2d->CreateWicBitmapRenderTarget(wicBmp.Get(), props, &rt))) {
                D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
                ComPtr<ID2D1Bitmap> d2dBase;
                if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(sw, sh),
                                               srcCanvas.pixels.data(), static_cast<UINT32>(srcCanvas.stride()),
                                               bmpProps, &d2dBase))) {
                    auto worldUnion = region.buildUnionGeometry(gfx().d2d.Get());
                    ComPtr<ID2D1TransformedGeometry> localUnion;
                    if (worldUnion) {
                        gfx().d2d->CreateTransformedGeometry(
                            worldUnion.Get(),
                            D2D1::Matrix3x2F::Translation(-static_cast<float>(bounds.left), -static_cast<float>(bounds.top)),
                            &localUnion);
                    }
                    D2D1_POINT_2F off{ -static_cast<float>(bounds.left), -static_cast<float>(bounds.top) };
                    rt->BeginDraw();
                    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                    ComPtr<ID2D1Layer> clipLayer;
                    bool pushedLayer = false;
                    if (localUnion && SUCCEEDED(rt->CreateLayer(nullptr, &clipLayer)) && clipLayer) {
                        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), localUnion.Get(), D2D1_ANTIALIAS_MODE_ALIASED),
                                      clipLayer.Get());
                        pushedLayer = true;
                    }
                    rt->DrawBitmap(d2dBase.Get(), D2D1::RectF(0, 0, static_cast<float>(sw), static_cast<float>(sh)));
                    for (const auto& item : items_) {
                        if (item.type != ToolType::Watermark) {
                            drawItem(rt.Get(), fullImg, item, false, off);
                        }
                    }
                    if (pushedLayer) rt->PopLayer();
                    if (SUCCEEDED(rt->EndDraw())) {
                        WICRect lockRect{ 0, 0, sw, sh };
                        wicBmp->CopyPixels(&lockRect, static_cast<UINT>(srcCanvas.stride()),
                                           static_cast<UINT>(srcCanvas.pixels.size()), srcCanvas.pixels.data());
                    }
                }
            }
        }
    }

    // 阶段 2：按 Snow Shot 同款 CompactionPlan 紧凑合并所有选区块（自动消掉分离区域间纯空白行/列，重叠区域保持异形）
    const int ow = plan.outputWidth;
    const int oh = plan.outputHeight;
    ImageBuffer compacted;
    compacted.width = ow;
    compacted.height = oh;
    compacted.pixels.assign(static_cast<size_t>(ow) * static_cast<size_t>(oh) * 4, 0);

    std::vector<uint8_t> outMask(static_cast<size_t>(ow) * static_cast<size_t>(oh), 0);
    for (const auto& tile : plan.tiles) {
        const int tw = rectW(tile.srcLocal);
        const int th = rectH(tile.srcLocal);
        for (int y = 0; y < th; ++y) {
            const int sy = tile.srcLocal.top + y;
            const int dy = tile.dstPos.y + y;
            if (sy < 0 || sy >= sh || dy < 0 || dy >= oh) continue;
            const uint8_t* mSrc = srcMask.data() + static_cast<size_t>(sy) * sw + tile.srcLocal.left;
            const uint8_t* pSrc = srcCanvas.pixels.data() + (static_cast<size_t>(sy) * sw + tile.srcLocal.left) * 4;
            uint8_t* mDst = outMask.data() + static_cast<size_t>(dy) * ow + tile.dstPos.x;
            uint8_t* pDst = compacted.pixels.data() + (static_cast<size_t>(dy) * ow + tile.dstPos.x) * 4;
            for (int x = 0; x < tw; ++x) {
                if (mSrc[x]) {
                    mDst[x] = 1;
                    pDst[x * 4 + 0] = pSrc[x * 4 + 0];
                    pDst[x * 4 + 1] = pSrc[x * 4 + 1];
                    pDst[x * 4 + 2] = pSrc[x * 4 + 2];
                    pDst[x * 4 + 3] = 255;
                }
            }
        }
    }

    // 阶段 3：水印在紧凑合并后的最终画布上统一连贯铺满，并严格裁剪在有效像素内部（空白角落绝不污染）
    if (hasWatermark && gfx().init()) {
        SelectionRegion compactReg;
        for (const RECT& cr : plan.compactRects) compactReg.addRect(cr);
        auto compactUnion = compactReg.buildUnionGeometry(gfx().d2d.Get());

        ComPtr<IWICBitmap> wicBmp;
        if (SUCCEEDED(gfx().wic->CreateBitmap(static_cast<UINT>(ow), static_cast<UINT>(oh),
                                              GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wicBmp))) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                96.0f, 96.0f);
            ComPtr<ID2D1RenderTarget> rt;
            if (SUCCEEDED(gfx().d2d->CreateWicBitmapRenderTarget(wicBmp.Get(), props, &rt))) {
                D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
                ComPtr<ID2D1Bitmap> d2dBase;
                if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(ow, oh),
                                               compacted.pixels.data(), static_cast<UINT32>(compacted.stride()),
                                               bmpProps, &d2dBase))) {
                    rt->BeginDraw();
                    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
                    ComPtr<ID2D1Layer> clipLayer;
                    bool pushedLayer = false;
                    if (compactUnion && SUCCEEDED(rt->CreateLayer(nullptr, &clipLayer)) && clipLayer) {
                        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), compactUnion.Get(), D2D1_ANTIALIAS_MODE_ALIASED),
                                      clipLayer.Get());
                        pushedLayer = true;
                    }
                    rt->DrawBitmap(d2dBase.Get(), D2D1::RectF(0, 0, static_cast<float>(ow), static_cast<float>(oh)));
                    for (const auto& item : items_) {
                        if (item.type == ToolType::Watermark) {
                            drawWatermarkTiled(rt.Get(), D2D1::RectF(0, 0, static_cast<float>(ow), static_cast<float>(oh)),
                                               item.text, item.fontFamily, item.fontSize, item.colorRgb,
                                               item.watermarkAngle, item.watermarkOpacity, 1.0f);
                        }
                    }
                    if (pushedLayer) rt->PopLayer();
                    if (SUCCEEDED(rt->EndDraw())) {
                        WICRect lockRect{ 0, 0, ow, oh };
                        if (SUCCEEDED(wicBmp->CopyPixels(&lockRect, static_cast<UINT>(compacted.stride()),
                                                         static_cast<UINT>(compacted.pixels.size()),
                                                         compacted.pixels.data()))) {
                            const size_t totalPx = static_cast<size_t>(ow) * static_cast<size_t>(oh);
                            uint8_t* dst = compacted.pixels.data();
                            for (size_t i = 0; i < totalPx; ++i) {
                                if (outMask[i]) {
                                    dst[i * 4 + 3] = 255;
                                } else {
                                    dst[i * 4 + 0] = 0;
                                    dst[i * 4 + 1] = 0;
                                    dst[i * 4 + 2] = 0;
                                    dst[i * 4 + 3] = 0;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    return compacted;
}

ImageBuffer AnnotationDocument::composeOnMerged(const ImageBuffer& mergedBase, const RECT& mergedScreenRect,
                                                const SelectionRegion& localCompactRegion) const {
    if (mergedBase.empty() || items_.empty() || !gfx().init()) {
        return mergedBase;
    }

    const int w = mergedBase.width;
    const int h = mergedBase.height;
    const bool hasAlpha = imageHasTransparency(mergedBase);

    // 预乘底图上传给 D2D WIC RenderTarget
    ImageBuffer premul = mergedBase;
    if (hasAlpha) {
        for (size_t i = 0; i < premul.pixels.size(); i += 4) {
            const uint32_t a = premul.pixels[i + 3];
            if (a == 0) {
                premul.pixels[i + 0] = premul.pixels[i + 1] = premul.pixels[i + 2] = 0;
            } else if (a < 255) {
                premul.pixels[i + 0] = static_cast<uint8_t>((premul.pixels[i + 0] * a + 127) / 255);
                premul.pixels[i + 1] = static_cast<uint8_t>((premul.pixels[i + 1] * a + 127) / 255);
                premul.pixels[i + 2] = static_cast<uint8_t>((premul.pixels[i + 2] * a + 127) / 255);
            }
        }
    }

    ComPtr<IWICBitmap> wicBmp;
    if (FAILED(gfx().wic->CreateBitmap(static_cast<UINT>(w), static_cast<UINT>(h),
                                       GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &wicBmp))) {
        return mergedBase;
    }

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1RenderTarget> rt;
    if (FAILED(gfx().d2d->CreateWicBitmapRenderTarget(wicBmp.Get(), props, &rt))) {
        return mergedBase;
    }

    D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          hasAlpha ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    ComPtr<ID2D1Bitmap> d2dBase;
    if (FAILED(rt->CreateBitmap(D2D1::SizeU(w, h),
                                premul.pixels.data(), static_cast<UINT32>(premul.stride()),
                                bmpProps, &d2dBase))) {
        return mergedBase;
    }

    ComPtr<ID2D1PathGeometry> clipGeo;
    if (hasAlpha && !localCompactRegion.empty()) {
        clipGeo = localCompactRegion.buildUnionGeometry(gfx().d2d.Get());
    }

    const float ox = static_cast<float>(mergedScreenRect.left);
    const float oy = static_cast<float>(mergedScreenRect.top);
    const int iox = mergedScreenRect.left;
    const int ioy = mergedScreenRect.top;

    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    ComPtr<ID2D1Layer> clipLayer;
    bool pushedLayer = false;
    if (clipGeo && SUCCEEDED(rt->CreateLayer(nullptr, &clipLayer)) && clipLayer) {
        rt->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clipGeo.Get(), D2D1_ANTIALIAS_MODE_ALIASED),
                      clipLayer.Get());
        pushedLayer = true;
    }

    rt->DrawBitmap(d2dBase.Get(), D2D1::RectF(0, 0, static_cast<float>(w), static_cast<float>(h)));
    for (const auto& item : items_) {
        if (item.type == ToolType::Watermark) {
            drawWatermarkTiled(rt.Get(), D2D1::RectF(0, 0, static_cast<float>(w), static_cast<float>(h)),
                               item.text, item.fontFamily, item.fontSize, item.colorRgb,
                               item.watermarkAngle, item.watermarkOpacity, 1.0f);
        } else {
            Annotation shifted = item;
            shifted.start.x -= ox; shifted.start.y -= oy;
            shifted.end.x   -= ox; shifted.end.y   -= oy;
            shifted.angleEnd.x -= ox; shifted.angleEnd.y -= oy;
            for (auto& pt : shifted.points) { pt.x -= ox; pt.y -= oy; }
            if (!shifted.erasePatch.empty()) OffsetRect(&shifted.eraseRect, -iox, -ioy);
            drawItem(rt.Get(), mergedBase, shifted, false, D2D1::Point2F(0.0f, 0.0f));
        }
    }

    if (pushedLayer) rt->PopLayer();
    if (FAILED(rt->EndDraw())) return mergedBase;

    ImageBuffer result;
    result.width = w;
    result.height = h;
    result.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    WICRect lockRect{ 0, 0, w, h };
    if (SUCCEEDED(wicBmp->CopyPixels(&lockRect, static_cast<UINT>(result.stride()),
                                     static_cast<UINT>(result.pixels.size()), result.pixels.data()))) {
        const size_t totalPx = static_cast<size_t>(w) * static_cast<size_t>(h);
        const uint8_t* orig = mergedBase.pixels.data();
        uint8_t* dst = result.pixels.data();
        for (size_t i = 0; i < totalPx; ++i) {
            if (orig[i * 4 + 3] == 0) {
                dst[i * 4 + 0] = 0;
                dst[i * 4 + 1] = 0;
                dst[i * 4 + 2] = 0;
                dst[i * 4 + 3] = 0;
            } else {
                dst[i * 4 + 3] = 255;
            }
        }
        return result;
    }
    return mergedBase;
}

namespace {

struct FontPreset {
    const wchar_t* family;
    const wchar_t* label;
};

constexpr FontPreset kFontPresets[] = {
    { L"Microsoft YaHei UI", L"微软雅黑" },
    { L"SimHei",             L"黑体" },
    { L"SimSun",             L"宋体" },
    { L"KaiTi",              L"楷体" },
    { L"FangSong",           L"仿宋" },
    { L"DengXian",           L"等线" },
    { L"YouYuan",            L"幼圆" },
    { L"LiSu",               L"隶书" },
    { L"Segoe UI",           L"Segoe UI" },
    { L"Consolas",           L"Consolas (等宽)" },
    { L"Arial",              L"Arial" },
    { L"Times New Roman",    L"Times New Roman" },
};

std::wstring readLocalizedName(IDWriteLocalizedStrings* names, const wchar_t* locale) {
    if (!names) return {};
    UINT32 idx = 0;
    BOOL exists = FALSE;
    if (FAILED(names->FindLocaleName(locale, &idx, &exists)) || !exists) return {};
    UINT32 len = 0;
    if (FAILED(names->GetStringLength(idx, &len)) || len == 0) return {};
    std::wstring buf(len + 1, L'\0');
    if (FAILED(names->GetString(idx, buf.data(), len + 1))) return {};
    buf.resize(len);
    return buf;
}

std::wstring resolveDWriteFamilyFromLogFont(const LOGFONTW& lf) {
    if (gfx().init()) {
        ComPtr<IDWriteGdiInterop> gdiInterop;
        if (SUCCEEDED(gfx().dwrite->GetGdiInterop(&gdiInterop))) {
            ComPtr<IDWriteFont> dwFont;
            if (SUCCEEDED(gdiInterop->CreateFontFromLOGFONT(&lf, &dwFont)) && dwFont) {
                ComPtr<IDWriteFontFamily> dwFam;
                if (SUCCEEDED(dwFont->GetFontFamily(&dwFam)) && dwFam) {
                    ComPtr<IDWriteLocalizedStrings> names;
                    if (SUCCEEDED(dwFam->GetFamilyNames(&names)) && names) {
                        std::wstring en = readLocalizedName(names.Get(), L"en-US");
                        if (!en.empty()) return en;
                        UINT32 len = 0;
                        if (names->GetCount() > 0 && SUCCEEDED(names->GetStringLength(0, &len)) && len > 0) {
                            std::wstring first(len + 1, L'\0');
                            if (SUCCEEDED(names->GetString(0, first.data(), len + 1))) {
                                first.resize(len);
                                return first;
                            }
                        }
                    }
                }
            }
        }
    }
    return lf.lfFaceName;
}

} // namespace

std::wstring friendlyFontLabel(const std::wstring& family) {
    if (family.empty()) return L"微软雅黑";
    if (_wcsicmp(family.c_str(), L"Microsoft YaHei UI") == 0 ||
        _wcsicmp(family.c_str(), L"Microsoft YaHei") == 0) return L"微软雅黑";
    if (_wcsicmp(family.c_str(), L"SimHei") == 0)   return L"黑体";
    if (_wcsicmp(family.c_str(), L"SimSun") == 0)   return L"宋体";
    if (_wcsicmp(family.c_str(), L"NSimSun") == 0)  return L"新宋体";
    if (_wcsicmp(family.c_str(), L"KaiTi") == 0)    return L"楷体";
    if (_wcsicmp(family.c_str(), L"FangSong") == 0) return L"仿宋";
    if (_wcsicmp(family.c_str(), L"DengXian") == 0) return L"等线";
    if (_wcsicmp(family.c_str(), L"YouYuan") == 0)  return L"幼圆";
    if (_wcsicmp(family.c_str(), L"LiSu") == 0)     return L"隶书";
    if (_wcsicmp(family.c_str(), L"Consolas") == 0) return L"Consolas";

    if (gfx().init()) {
        ComPtr<IDWriteFontCollection> coll;
        if (SUCCEEDED(gfx().dwrite->GetSystemFontCollection(&coll, FALSE)) && coll) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(coll->FindFamilyName(family.c_str(), &idx, &exists)) && exists) {
                ComPtr<IDWriteFontFamily> dwFam;
                if (SUCCEEDED(coll->GetFontFamily(idx, &dwFam)) && dwFam) {
                    ComPtr<IDWriteLocalizedStrings> names;
                    if (SUCCEEDED(dwFam->GetFamilyNames(&names)) && names) {
                        std::wstring zh = readLocalizedName(names.Get(), L"zh-CN");
                        if (!zh.empty()) return zh;
                    }
                }
            }
        }
    }
    return family;
}

namespace {

struct DarkMenuItem {
    UINT id = 0;
    std::wstring label;
    bool checked = false;
    bool separator = false;
};

struct DarkPopupState {
    std::vector<DarkMenuItem> items;
    std::vector<D2D1_RECT_F> itemRects;
    bool horizontal = false;
    bool dwmBorder = false;
    float dpi = 1.0f;
    int width = 0;
    int height = 0;
    int hoverIdx = -1;
    int pressedIdx = -1;
    bool trackingLeave = false;
    UINT chosenId = 0;
    bool done = false;
    ComPtr<ID2D1DCRenderTarget> rt;
};

int hitTestDarkPopup(const DarkPopupState& st, float x, float y) {
    for (size_t i = 0; i < st.items.size() && i < st.itemRects.size(); ++i) {
        if (st.items[i].separator) continue;
        const auto& r = st.itemRects[i];
        if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void paintDarkPopup(HWND hwnd, DarkPopupState& st) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    if (!hdc) return;

    const int w = std::max(1, st.width);
    const int h = std::max(1, st.height);
    const float d = st.dpi;

    HDC memDC = CreateCompatibleDC(hdc);
    HBITMAP bmp = memDC ? CreateCompatibleBitmap(hdc, w, h) : nullptr;
    HGDIOBJ oldBmp = (memDC && bmp) ? SelectObject(memDC, bmp) : nullptr;

    bool painted = false;
    if (memDC && bmp && gfx().init()) {
        if (!st.rt) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                96.0f, 96.0f);
            gfx().d2d->CreateDCRenderTarget(&props, st.rt.ReleaseAndGetAddressOf());
        }
        RECT bindRc{ 0, 0, w, h };
        if (st.rt && SUCCEEDED(st.rt->BindDC(memDC, &bindRc))) {
            st.rt->BeginDraw();
            st.rt->Clear(colorFromRGB(0x1E293B, 1.0f));

            ComPtr<ID2D1SolidColorBrush> brush;
            st.rt->CreateSolidColorBrush(colorFromRGB(0xFFFFFF, 1.0f), brush.GetAddressOf());

            if (!st.dwmBorder && brush) {
                brush->SetColor(colorFromRGB(0x475569, 0.95f));
                st.rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, static_cast<float>(w) - 0.5f, static_cast<float>(h) - 0.5f),
                                     brush.Get(), 1.0f);
            }

            ComPtr<IDWriteTextFormat> fmt;
            gfx().dwrite->CreateTextFormat(
                L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                13.0f * d, L"zh-CN", fmt.GetAddressOf());
            if (fmt) {
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                fmt->SetTextAlignment(st.horizontal ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_LEADING);
            }

            const float itemRadius = 6.0f * d;
            for (size_t i = 0; i < st.items.size() && i < st.itemRects.size(); ++i) {
                const auto& item = st.items[i];
                const auto& r = st.itemRects[i];
                if (item.separator) {
                    if (brush) {
                        brush->SetColor(colorFromRGB(0x334155, 0.95f));
                        float midY = (r.top + r.bottom) * 0.5f;
                        st.rt->DrawLine(D2D1::Point2F(r.left + 6.0f * d, midY),
                                        D2D1::Point2F(r.right - 6.0f * d, midY),
                                        brush.Get(), 1.0f);
                    }
                    continue;
                }

                const bool hovered = (static_cast<int>(i) == st.hoverIdx);
                const bool checked = item.checked;
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, itemRadius, itemRadius);

                if (brush) {
                    if (st.horizontal && checked) {
                        brush->SetColor(colorFromRGB(0x0284C7, 0.95f));
                        st.rt->FillRoundedRectangle(rr, brush.Get());
                    } else if (hovered) {
                        brush->SetColor(colorFromRGB(0x334155, 0.98f));
                        st.rt->FillRoundedRectangle(rr, brush.Get());
                    } else if (checked) {
                        brush->SetColor(colorFromRGB(0x0284C7, 0.24f));
                        st.rt->FillRoundedRectangle(rr, brush.Get());
                    }

                    if (checked && !st.horizontal) {
                        brush->SetColor(colorFromRGB(0x38BDF8, 0.45f));
                        st.rt->DrawRoundedRectangle(rr, brush.Get(), 1.0f);
                    }
                }

                if (brush && fmt) {
                    if (st.horizontal && checked) {
                        brush->SetColor(colorFromRGB(0xFFFFFF, 1.0f));
                    } else if (checked) {
                        brush->SetColor(colorFromRGB(0x38BDF8, 1.0f));
                    } else {
                        brush->SetColor(colorFromRGB(0xF1F5F9, 1.0f));
                    }

                    D2D1_RECT_F textRc = st.horizontal
                        ? r
                        : D2D1::RectF(r.left + 11.0f * d, r.top, r.right - 26.0f * d, r.bottom);
                    st.rt->DrawTextW(item.label.c_str(), static_cast<UINT32>(item.label.size()),
                                     fmt.Get(), textRc, brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);

                    // 竖向菜单选中项右侧绘制精致矢量对勾
                    if (!st.horizontal && checked) {
                        float cx = r.right - 14.0f * d;
                        float cy = (r.top + r.bottom) * 0.5f;
                        brush->SetColor(colorFromRGB(0x38BDF8, 1.0f));
                        st.rt->DrawLine(D2D1::Point2F(cx - 4.0f * d, cy + 0.2f * d),
                                        D2D1::Point2F(cx - 1.2f * d, cy + 3.2f * d),
                                        brush.Get(), std::max(1.4f, 1.6f * d));
                        st.rt->DrawLine(D2D1::Point2F(cx - 1.2f * d, cy + 3.2f * d),
                                        D2D1::Point2F(cx + 4.2f * d, cy - 3.0f * d),
                                        brush.Get(), std::max(1.4f, 1.6f * d));
                    }
                }
            }

            HRESULT hr = st.rt->EndDraw();
            if (hr == D2DERR_RECREATE_TARGET) {
                st.rt.Reset();
            }
            BitBlt(hdc, 0, 0, w, h, memDC, 0, 0, SRCCOPY);
            painted = true;
        }
    }

    if (!painted) {
        HBRUSH fb = CreateSolidBrush(RGB(0x1E, 0x29, 0x3B));
        RECT rc{ 0, 0, w, h };
        FillRect(hdc, &rc, fb);
        DeleteObject(fb);
    }

    if (oldBmp) SelectObject(memDC, oldBmp);
    if (bmp) DeleteObject(bmp);
    if (memDC) DeleteDC(memDC);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK darkPopupWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<DarkPopupState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (st) paintDarkPopup(hwnd, *st);
        return 0;
    case WM_SETCURSOR:
        if (st && LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, st->hoverIdx >= 0 ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE:
        if (st) {
            if (!st->trackingLeave) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                st->trackingLeave = true;
            }
            int idx = hitTestDarkPopup(*st, static_cast<float>(GET_X_LPARAM(lp)),
                                       static_cast<float>(GET_Y_LPARAM(lp)));
            if (idx != st->hoverIdx) {
                st->hoverIdx = idx;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    case WM_MOUSELEAVE:
        if (st) {
            st->trackingLeave = false;
            if (st->hoverIdx != -1) {
                st->hoverIdx = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    case WM_LBUTTONDOWN:
        if (st) {
            int idx = hitTestDarkPopup(*st, static_cast<float>(GET_X_LPARAM(lp)),
                                       static_cast<float>(GET_Y_LPARAM(lp)));
            st->pressedIdx = idx;
            if (idx != st->hoverIdx) {
                st->hoverIdx = idx;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;
    case WM_LBUTTONUP:
        if (st) {
            int idx = hitTestDarkPopup(*st, static_cast<float>(GET_X_LPARAM(lp)),
                                       static_cast<float>(GET_Y_LPARAM(lp)));
            if (idx >= 0 && idx == st->pressedIdx && idx < static_cast<int>(st->items.size())) {
                st->chosenId = st->items[idx].id;
                st->done = true;
            }
            st->pressedIdx = -1;
        }
        return 0;
    case WM_RBUTTONDOWN:
        if (st) st->done = true;
        return 0;
    case WM_KEYDOWN:
        if (st) {
            if (wp == VK_ESCAPE) {
                st->done = true;
                return 0;
            }
            if (wp == VK_RETURN && st->hoverIdx >= 0 && st->hoverIdx < static_cast<int>(st->items.size()) &&
                !st->items[st->hoverIdx].separator) {
                st->chosenId = st->items[st->hoverIdx].id;
                st->done = true;
                return 0;
            }
            int step = 0;
            if ((!st->horizontal && wp == VK_DOWN) || (st->horizontal && wp == VK_RIGHT)) step = 1;
            else if ((!st->horizontal && wp == VK_UP) || (st->horizontal && wp == VK_LEFT)) step = -1;
            if (step != 0 && !st->items.empty()) {
                int n = static_cast<int>(st->items.size());
                int cur = st->hoverIdx;
                for (int tries = 0; tries < n; ++tries) {
                    cur = (cur < 0) ? (step > 0 ? 0 : n - 1) : (cur + step + n) % n;
                    if (!st->items[cur].separator) {
                        st->hoverIdx = cur;
                        InvalidateRect(hwnd, nullptr, FALSE);
                        break;
                    }
                }
                return 0;
            }
        }
        break;
    case WM_ACTIVATE:
        if (st && LOWORD(wp) == WA_INACTIVE) {
            st->done = true;
        }
        return 0;
    case WM_CLOSE:
        if (st) st->done = true;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

UINT showDarkToolPopup(HWND owner, POINT screenPt, const std::vector<DarkMenuItem>& items,
                       bool horizontal, const RECT* excludeScreenRect) {
    if (items.empty()) return 0;

    static constexpr wchar_t kCls[] = L"YGShot_DarkToolPopup";
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DROPSHADOW;
    wc.lpfnWndProc = darkPopupWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    DarkPopupState st;
    st.items = items;
    st.horizontal = horizontal;
    st.dpi = std::max(1.0f, getDpiScaleForPoint(screenPt));
    const float d = st.dpi;

    // 测量每项文本宽度以计算精准窗口尺寸
    ComPtr<IDWriteTextFormat> fmt;
    if (gfx().init()) {
        gfx().dwrite->CreateTextFormat(
            L"Microsoft YaHei UI", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            13.0f * d, L"zh-CN", fmt.GetAddressOf());
        if (fmt) fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    auto measureLabelW = [&](const std::wstring& s) -> float {
        if (s.empty()) return 20.0f * d;
        if (gfx().dwrite && fmt) {
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(gfx().dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()),
                                                         fmt.Get(), 800.0f, 60.0f, layout.GetAddressOf())) && layout) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    return std::ceil(tm.widthIncludingTrailingWhitespace);
                }
            }
        }
        return static_cast<float>(s.size()) * 11.0f * d;
    };

    const float pad = 6.0f * d;
    const float itemH = 30.0f * d;
    const float gap = horizontal ? 4.0f * d : 2.0f * d;
    const float sepH = 9.0f * d;

    st.itemRects.resize(items.size());
    if (horizontal) {
        float x = pad;
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].separator) {
                st.itemRects[i] = D2D1::RectF(x, pad, x + 5.0f * d, pad + itemH);
                x += 5.0f * d + gap;
                continue;
            }
            float w = std::max(38.0f * d, measureLabelW(items[i].label) + 18.0f * d);
            st.itemRects[i] = D2D1::RectF(x, pad, x + w, pad + itemH);
            x += w + gap;
        }
        if (!items.empty()) x -= gap;
        st.width = static_cast<int>(std::ceil(x + pad));
        st.height = static_cast<int>(std::ceil(itemH + pad * 2.0f));
    } else {
        float maxW = 116.0f * d;
        for (const auto& it : items) {
            if (!it.separator) {
                maxW = std::max(maxW, measureLabelW(it.label) + 42.0f * d);
            }
        }
        maxW = std::min(maxW, 280.0f * d);
        float y = pad;
        for (size_t i = 0; i < items.size(); ++i) {
            float h = items[i].separator ? sepH : itemH;
            st.itemRects[i] = D2D1::RectF(pad, y, pad + maxW, y + h);
            y += h + gap;
        }
        if (!items.empty()) y -= gap;
        st.width = static_cast<int>(std::ceil(maxW + pad * 2.0f));
        st.height = static_cast<int>(std::ceil(y + pad));
    }

    // 计算弹窗坐标：优先在锚点下方展开，越界时自动翻至上方并贴合显示器工作区
    HMONITOR mon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    RECT work = (mon && GetMonitorInfoW(mon, &mi)) ? mi.rcWork
              : RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };

    const int margin = static_cast<int>(std::lround(4.0f * d));
    int posX = screenPt.x;
    int posY = screenPt.y;
    if (excludeScreenRect) {
        if (horizontal) {
            posX = (excludeScreenRect->left + excludeScreenRect->right) / 2 - st.width / 2;
        } else {
            posX = excludeScreenRect->left;
        }
        posY = excludeScreenRect->bottom + margin;
        if (posY + st.height > work.bottom - 6 && excludeScreenRect->top - margin - st.height >= work.top + 6) {
            posY = excludeScreenRect->top - margin - st.height;
        }
    } else if (posY + st.height > work.bottom - 6) {
        posY = std::max<int>(work.top + 6, screenPt.y - st.height - margin);
    }
    posX = std::clamp<int>(posX, work.left + 6, std::max<int>(work.left + 6, work.right - st.width - 6));
    posY = std::clamp<int>(posY, work.top + 6, std::max<int>(work.top + 6, work.bottom - st.height - 6));

    if (GetCapture()) ReleaseCapture();

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kCls, L"",
        WS_POPUP,
        posX, posY, st.width, st.height,
        owner, nullptr, hInst, &st);
    if (!hwnd) return 0;

    // Win11 原生 8px 圆角 + 石板灰细边框（Win10/Win7 上安全忽略，由 D2D 绘制边框）
    const DWORD cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &cornerPref, sizeof(cornerPref));
    const COLORREF borderCol = RGB(0x47, 0x55, 0x69);
    if (SUCCEEDED(DwmSetWindowAttribute(hwnd, 34 /* DWMWA_BORDER_COLOR */, &borderCol, sizeof(borderCol)))) {
        st.dwmBorder = true;
    }

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);

    MSG msg{};
    while (!st.done) {
        BOOL r = GetMessageW(&msg, nullptr, 0, 0);
        if (r <= 0) {
            if (r == 0) PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if (msg.hwnd != hwnd) {
            if (msg.message == WM_LBUTTONDOWN || msg.message == WM_RBUTTONDOWN ||
                msg.message == WM_MBUTTONDOWN || msg.message == WM_NCLBUTTONDOWN ||
                msg.message == WM_NCRBUTTONDOWN) {
                st.done = true;
                break;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    st.rt.Reset();
    DestroyWindow(hwnd);
    if (owner && IsWindow(owner)) {
        SetForegroundWindow(owner);
        SetFocus(owner);
    }
    return st.chosenId;
}

} // namespace

bool pickFontFamilyMenu(HWND owner, POINT screenPt, const std::wstring& currentFamily,
                        std::wstring& outFamily, const RECT* excludeScreenRect) {
    const std::wstring cur = currentFamily.empty() ? L"Microsoft YaHei UI" : currentFamily;
    ComPtr<IDWriteFontCollection> coll;
    if (gfx().init()) {
        gfx().dwrite->GetSystemFontCollection(&coll, FALSE);
    }

    std::vector<std::wstring> menuFamilies;
    std::vector<std::wstring> menuLabels;
    bool curInPresets = false;
    for (const auto& p : kFontPresets) {
        if (coll) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (FAILED(coll->FindFamilyName(p.family, &idx, &exists)) || !exists) continue;
        }
        menuFamilies.emplace_back(p.family);
        menuLabels.emplace_back(p.label);
        if (_wcsicmp(cur.c_str(), p.family) == 0) {
            curInPresets = true;
        }
    }

    constexpr UINT kCmdCurCustom = 1000;
    constexpr UINT kCmdPresetBase = 1001;
    constexpr UINT kCmdMoreFonts = 2000;

    std::vector<DarkMenuItem> items;
    if (!curInPresets) {
        items.push_back({ kCmdCurCustom, friendlyFontLabel(cur), true, false });
        items.push_back({ 0, L"", false, true });
    }
    for (size_t i = 0; i < menuFamilies.size(); ++i) {
        bool checked = (_wcsicmp(cur.c_str(), menuFamilies[i].c_str()) == 0);
        items.push_back({ kCmdPresetBase + static_cast<UINT>(i), menuLabels[i], checked, false });
    }
    if (!menuFamilies.empty()) {
        items.push_back({ 0, L"", false, true });
    }
    items.push_back({ kCmdMoreFonts, tr(StrId::MoreSystemFonts), false, false });

    UINT cmd = showDarkToolPopup(owner, screenPt, items, false, excludeScreenRect);
    if (cmd == 0 || cmd == kCmdCurCustom) {
        return false;
    }
    if (cmd >= kCmdPresetBase && cmd < kCmdPresetBase + static_cast<UINT>(menuFamilies.size())) {
        outFamily = menuFamilies[cmd - kCmdPresetBase];
        return true;
    }
    if (cmd == kCmdMoreFonts) {
        LOGFONTW lf{};
        lf.lfHeight = -18;
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        lstrcpynW(lf.lfFaceName, cur.c_str(), LF_FACESIZE);

        CHOOSEFONTW cf{};
        cf.lStructSize = sizeof(cf);
        cf.hwndOwner = owner;
        cf.lpLogFont = &lf;
        cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_FORCEFONTEXIST | CF_NOSCRIPTSEL | CF_NOVERTFONTS;
        if (ChooseFontW(&cf) && lf.lfFaceName[0] != L'\0') {
            std::wstring resolved = resolveDWriteFamilyFromLogFont(lf);
            if (!resolved.empty()) {
                outFamily = std::move(resolved);
                return true;
            }
        }
    }
    return false;
}

const wchar_t* distanceUnitLabel(DistanceUnit unit) {
    switch (unit) {
    case DistanceUnit::Mm: return L"mm";
    case DistanceUnit::Cm: return L"cm";
    case DistanceUnit::M:  return L"m";
    case DistanceUnit::Km: return L"km";
    case DistanceUnit::Px: return L"px";
    case DistanceUnit::Pt: return L"pt";
    case DistanceUnit::In: return L"in";
    case DistanceUnit::Ft: return L"ft";
    case DistanceUnit::Um: return L"μm";
    default:               return L"mm";
    }
}

std::wstring formatDistanceNumber(float lenPx, DistanceUnit unit, int decimals, bool hasCustom, double customValue) {
    double val = 0.0;
    if (hasCustom) {
        val = customValue;
    } else {
        const double px = static_cast<double>(lenPx);
        switch (unit) {
        case DistanceUnit::Px: val = px; break;
        case DistanceUnit::Mm: val = px * 25.4 / 96.0; break;
        case DistanceUnit::Cm: val = px * 2.54 / 96.0; break;
        case DistanceUnit::M:  val = px * 0.0254 / 96.0; break;
        case DistanceUnit::Km: val = px * 0.0000254 / 96.0; break;
        case DistanceUnit::Pt: val = px * 72.0 / 96.0; break;
        case DistanceUnit::In: val = px / 96.0; break;
        case DistanceUnit::Ft: val = px / (96.0 * 12.0); break;
        case DistanceUnit::Um: val = px * 25400.0 / 96.0; break;
        default:               val = px * 25.4 / 96.0; break;
        }
    }
    int dec = std::clamp(decimals, 0, 3);
    wchar_t buf[64]{};
    swprintf_s(buf, L"%.*f", dec, val);
    return buf;
}

std::wstring formatDistanceLabel(float lenPx, DistanceUnit unit, int decimals, bool hasCustom, double customValue) {
    return formatDistanceNumber(lenPx, unit, decimals, hasCustom, customValue) + L" " + distanceUnitLabel(unit);
}

std::wstring formatDistanceShortNumber(double val) {
    wchar_t buf[64]{};
    swprintf_s(buf, L"%.3f", val);
    std::wstring s(buf);
    if (s.find(L'.') != std::wstring::npos) {
        while (!s.empty() && s.back() == L'0') s.pop_back();
        if (!s.empty() && s.back() == L'.') s.pop_back();
    }
    return s;
}

bool parseDistanceCustomInput(const std::wstring& input, bool& outHasCustom, double& outValue) {
    size_t a = 0, b = input.size();
    while (a < b && std::iswspace(input[a])) ++a;
    while (b > a && std::iswspace(input[b - 1])) --b;
    std::wstring trimmed = input.substr(a, b - a);
    if (trimmed.empty()) {
        outHasCustom = false;
        outValue = 0.0;
        return true;
    }
    wchar_t* endPtr = nullptr;
    double parsed = wcstod(trimmed.c_str(), &endPtr);
    if (endPtr == trimmed.c_str() || !std::isfinite(parsed)) {
        return false;
    }
    while (*endPtr && std::iswspace(*endPtr)) ++endPtr;
    if (*endPtr != L'\0') {
        return false;
    }
    outHasCustom = true;
    outValue = parsed;
    return true;
}

bool pickDistanceMoreUnitMenu(HWND owner, POINT screenPt, DistanceUnit currentUnit,
                              DistanceUnit& outUnit, const RECT* excludeScreenRect) {
    static constexpr DistanceUnit kMoreUnits[5] = {
        DistanceUnit::Px, DistanceUnit::Pt, DistanceUnit::In, DistanceUnit::Ft, DistanceUnit::Um
    };
    std::vector<DarkMenuItem> items;
    items.reserve(5);
    for (UINT i = 0; i < 5; ++i) {
        items.push_back({ 100 + i, distanceUnitLabel(kMoreUnits[i]), currentUnit == kMoreUnits[i], false });
    }
    UINT cmd = showDarkToolPopup(owner, screenPt, items, true, excludeScreenRect);
    if (cmd >= 100 && cmd < 105) {
        outUnit = kMoreUnits[cmd - 100];
        return true;
    }
    return false;
}

bool pickDistanceDecimalsMenu(HWND owner, POINT screenPt, int currentDecimals,
                              int& outDecimals, const RECT* excludeScreenRect) {
    static constexpr StrId kDecStrs[4] = {
        StrId::DistDec0, StrId::DistDec1, StrId::DistDec2, StrId::DistDec3
    };
    std::vector<DarkMenuItem> items;
    items.reserve(4);
    for (UINT i = 0; i < 4; ++i) {
        items.push_back({ 200 + i, tr(kDecStrs[i]), currentDecimals == static_cast<int>(i), false });
    }
    UINT cmd = showDarkToolPopup(owner, screenPt, items, false, excludeScreenRect);
    if (cmd >= 200 && cmd < 204) {
        outDecimals = static_cast<int>(cmd - 200);
        return true;
    }
    return false;
}

} // namespace yg
