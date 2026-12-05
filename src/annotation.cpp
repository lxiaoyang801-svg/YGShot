#include "annotation.h"
#include "lang.h"
#include "capture.h"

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
    for (auto& pt : a.points) {
        pt.x += dx;
        pt.y += dy;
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
    case ToolType::Mosaic:
    case ToolType::Blur:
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
    case ToolType::Magnifier: {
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
    constexpr float kBaseTol = 10.0f;
    for (int i = static_cast<int>(items_.size()) - 1; i >= 0; --i) {
        const auto& a = items_[i];
        const float kTol = std::max(kBaseTol, a.strokeWidth + 6.0f);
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
            if (std::abs(norm - 1.0f) <= std::max(0.18f, tolNorm)) return i;
            break;
        }
        case ToolType::Line:
        case ToolType::Arrow: {
            if (distPointToSegment(pt, a.start, a.end) <= std::max(kTol, a.strokeWidth * 2.0f)) return i;
            break;
        }
        case ToolType::Pen:
        case ToolType::Highlighter: {
            float tol = a.type == ToolType::Highlighter ? std::max(12.0f, a.strokeWidth * 2.5f) : kTol;
            for (size_t k = 1; k < a.points.size(); ++k) {
                if (distPointToSegment(pt, a.points[k - 1], a.points[k]) <= tol) return i;
            }
            break;
        }
        case ToolType::Magnifier: {
            float cx = (a.start.x + a.end.x) * 0.5f;
            float cy = (a.start.y + a.end.y) * 0.5f;
            float r = std::max(18.0f, std::max(std::abs(a.end.x - a.start.x), std::abs(a.end.y - a.start.y)) * 0.5f);
            if (std::hypot(pt.x - cx, pt.y - cy) <= r + 4.0f) return i;
            break;
        }
        case ToolType::Mosaic:
        case ToolType::Blur: {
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
    case ToolType::Magnifier: {
        drawMagnifierCircle(rt, fullImg, a.start, a.end, a.colorRgb, a.zoom, off);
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
            rt->DrawRectangle(b, selBrush.Get(), 1.5f, dashStyle.Get());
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
        drawItem(rt.Get(), fullImg, item, false, off);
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

    HMENU menu = CreatePopupMenu();
    if (!menu) return false;

    constexpr UINT kCmdCurCustom = 1000;
    constexpr UINT kCmdPresetBase = 1001;
    constexpr UINT kCmdMoreFonts = 2000;

    if (!curInPresets) {
        std::wstring customLbl = friendlyFontLabel(cur);
        AppendMenuW(menu, MF_STRING | MF_CHECKED, kCmdCurCustom, customLbl.c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }

    for (size_t i = 0; i < menuFamilies.size(); ++i) {
        UINT flags = MF_STRING;
        if (_wcsicmp(cur.c_str(), menuFamilies[i].c_str()) == 0) {
            flags |= MF_CHECKED;
        }
        AppendMenuW(menu, flags, kCmdPresetBase + static_cast<UINT>(i), menuLabels[i].c_str());
    }

    if (!menuFamilies.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(menu, MF_STRING, kCmdMoreFonts, tr(StrId::MoreSystemFonts));

    if (owner) SetForegroundWindow(owner);
    TPMPARAMS tpm{};
    TPMPARAMS* pTpm = nullptr;
    if (excludeScreenRect) {
        tpm.cbSize = sizeof(tpm);
        tpm.rcExclude = *excludeScreenRect;
        pTpm = &tpm;
    }
    UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_VERTICAL | TPM_RIGHTBUTTON,
                                screenPt.x, screenPt.y, owner, pTpm);
    DestroyMenu(menu);
    if (owner) PostMessageW(owner, WM_NULL, 0, 0);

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

} // namespace yg
