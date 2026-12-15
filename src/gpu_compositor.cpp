#include "gpu_compositor.h"

#include <d2d1_1.h>
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <future>
#include <thread>

namespace yg {

namespace {

D2D1_RECT_F computeCamOverlayRect(const D2D1_RECT_F& dstRect, const CamOverlayConfig& cfg,
                                  float camAspect, float zoomScale) {
    const float fw = std::max(1.0f, dstRect.right - dstRect.left);
    const float fh = std::max(1.0f, dstRect.bottom - dstRect.top);
    const float minSide = std::min(fw, fh);

    // 运镜放大时按倍率柔和微缩避让（最多缩至 78%），既保留清晰人像又不挡画面焦点
    float shrink = 1.0f;
    if (cfg.autoShrinkOnZoom && zoomScale > 1.04f) {
        float t = std::clamp((zoomScale - 1.0f) / 1.5f, 0.0f, 1.0f);
        shrink = 1.0f - 0.22f * t;
    }

    const float ratio = std::clamp(cfg.sizeRatio, 0.12f, 0.36f) * shrink;
    float cw = 0.0f;
    float ch = 0.0f;
    if (cfg.style == 1 || cfg.style == 2) {
        // 圆形或圆角方形：等宽高（极端小画布下保证 lo <= hi 防止 std::clamp UB）
        const float hi = std::max(1.0f, minSide * 0.45f);
        const float lo = std::min(44.0f, hi);
        cw = ch = std::clamp(minSide * ratio * 1.15f, lo, hi);
    } else {
        // 矩形圆角：保持摄像头真实宽高比（默认 4:3 或 16:9）
        float asp = std::clamp(camAspect, 1.0f, 1.9f);
        const float hi = std::max(1.0f, fw * 0.42f);
        const float lo = std::min(64.0f, hi);
        cw = std::clamp(fw * ratio, lo, hi);
        ch = cw / asp;
        if (ch > fh * 0.42f) {
            ch = fh * 0.42f;
            cw = ch * asp;
        }
    }

    const float margin = std::max(10.0f, minSide * 0.032f);
    float x0 = dstRect.right - margin - cw;
    float y0 = dstRect.bottom - margin - ch;
    const float cx = (dstRect.left + dstRect.right - cw) * 0.5f;
    const float cy = (dstRect.top + dstRect.bottom - ch) * 0.5f;

    // 8 方位吸附：0=左上, 1=上中, 2=右上, 3=右中, 4=右下, 5=下中, 6=左下, 7=左中
    switch (std::clamp(cfg.position, 0, 7)) {
    case 0: x0 = dstRect.left + margin;      y0 = dstRect.top + margin; break;
    case 1: x0 = cx;                         y0 = dstRect.top + margin; break;
    case 2: x0 = dstRect.right - margin - cw; y0 = dstRect.top + margin; break;
    case 3: x0 = dstRect.right - margin - cw; y0 = cy; break;
    case 4: x0 = dstRect.right - margin - cw; y0 = dstRect.bottom - margin - ch; break;
    case 5: x0 = cx;                         y0 = dstRect.bottom - margin - ch; break;
    case 6: x0 = dstRect.left + margin;      y0 = dstRect.bottom - margin - ch; break;
    case 7: x0 = dstRect.left + margin;      y0 = cy; break;
    default: break;
    }
    return D2D1::RectF(x0, y0, x0 + cw, y0 + ch);
}

struct OverlayDrawCacheRef {
    ComPtr<ID2D1SolidColorBrush>* brush = nullptr;
    ComPtr<IDWriteTextFormat>* osdFmt = nullptr;
    float* osdFmtSize = nullptr;
    ComPtr<IDWriteTextLayout>* osdLayout = nullptr;
    std::wstring* osdText = nullptr;
    float* osdCapW = nullptr;
    float* osdMaxW = nullptr;
    ComPtr<ID2D1Layer>* camLayer = nullptr;
    ComPtr<ID2D1Geometry>* camClipGeo = nullptr;
    int* camClipStyle = nullptr;
    D2D1_RECT_F* camClipRect = nullptr;
    float* camClipRad = nullptr;
};

void drawEditorOverlaysD2DImpl(ID2D1RenderTarget* rt,
                               ID2D1Factory* d2dFactory,
                               IDWriteFactory* dwFactory,
                               const VideoEditProject& proj,
                               const CameraViewRect& cam,
                               int64_t srcMs,
                               const D2D1_RECT_F& dstRect,
                               ID2D1Bitmap* camBmp,
                               float camBmpW,
                               float camBmpH,
                               OverlayDrawCacheRef* cache) {
    if (!rt) return;
    const float fw = dstRect.right - dstRect.left;
    const float fh = dstRect.bottom - dstRect.top;
    if (fw < 8.0f || fh < 8.0f) return;

    ComPtr<ID2D1SolidColorBrush> localBr;
    ID2D1SolidColorBrush* br = nullptr;
    if (cache && cache->brush) {
        if (!(*cache->brush)) {
            rt->CreateSolidColorBrush(colorFromRGB(0xFFFFFF), cache->brush->GetAddressOf());
        }
        br = cache->brush->Get();
    } else {
        rt->CreateSolidColorBrush(colorFromRGB(0xFFFFFF), localBr.GetAddressOf());
        br = localBr.Get();
    }
    if (!br) return;

    const float uiScale = std::clamp(std::min(fw, fh) / 720.0f, 0.55f, 2.2f);

    // 1) 非破坏式点击波纹（对齐演示画布视觉：左键青蓝 #38BDF8、右键琥珀 #F97316、双击双扩散环）
    // cursorSamples 按时间单调递增，直接二分定位 [srcMs - kRippleLifeMs, srcMs] 窗口，彻底告别每帧 60000 条线性扫描！
    if (proj.showClickRipples && !proj.cursorSamples.empty()) {
        constexpr int64_t kRippleLifeMs = 460;
        const float viewW = std::max(0.02f, cam.srcRight - cam.srcLeft);
        const float viewH = std::max(0.02f, cam.srcBottom - cam.srcTop);
        const int64_t winStart = srcMs - kRippleLifeMs;
        auto it = std::lower_bound(proj.cursorSamples.begin(), proj.cursorSamples.end(), winStart,
                                   [](const CursorSample& s, int64_t t) { return s.timeMs < t; });
        if (it != proj.cursorSamples.end() && it->timeMs <= srcMs) {
            rt->PushAxisAlignedClip(dstRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            for (; it != proj.cursorSamples.end() && it->timeMs <= srcMs; ++it) {
                const auto& s = *it;
                if (s.eventType == CursorEventType::Move) continue;
                int64_t age = srcMs - s.timeMs;
                if (age < 0 || age > kRippleLifeMs) continue;
                float t = static_cast<float>(age) / static_cast<float>(kRippleLifeMs);
                float ease = 1.0f - (1.0f - t) * (1.0f - t);
                float alpha = std::clamp(1.0f - t, 0.0f, 1.0f);

                float nx = (s.cx - cam.srcLeft) / viewW;
                float ny = (s.cy - cam.srcTop) / viewH;
                if (nx < -0.1f || nx > 1.1f || ny < -0.1f || ny > 1.1f) continue;

                D2D1_POINT_2F center{ dstRect.left + nx * fw, dstRect.top + ny * fh };
                const uint32_t rgb = (s.eventType == CursorEventType::RightClick) ? 0xF97316 : 0x38BDF8;
                float rOuter = (10.0f + ease * 32.0f) * uiScale;
                float strokeW = (2.8f - 1.2f * t) * uiScale;

                br->SetColor(colorFromRGB(rgb, alpha * 0.22f));
                rt->FillEllipse(D2D1::Ellipse(center, rOuter * 0.72f, rOuter * 0.72f), br);
                br->SetColor(colorFromRGB(rgb, alpha * 0.92f));
                rt->DrawEllipse(D2D1::Ellipse(center, rOuter, rOuter), br, strokeW);

                if (s.eventType == CursorEventType::DoubleClick) {
                    float rInner = (6.0f + ease * 19.0f) * uiScale;
                    br->SetColor(colorFromRGB(0xFFFFFF, alpha * 0.85f));
                    rt->DrawEllipse(D2D1::Ellipse(center, rInner, rInner), br, strokeW * 0.75f);
                }
            }
            rt->PopAxisAlignedClip();
        }
    }

    // 2) 非破坏式按键 OSD 胶囊（底部居中深炭黑圆角，末 350ms 平滑淡出；二分 O(log N) 直接定位最后一条 <= srcMs）
    if (proj.showKeyOsd && dwFactory && !proj.keyEvents.empty()) {
        constexpr int64_t kKeyLifeMs = 1650;
        const KeystrokeEvent* active = nullptr;
        auto it = std::upper_bound(proj.keyEvents.begin(), proj.keyEvents.end(), srcMs,
                                   [](int64_t t, const KeystrokeEvent& k) { return t < k.timeMs; });
        if (it != proj.keyEvents.begin()) {
            const auto& cand = *(it - 1);
            const int64_t age = srcMs - cand.timeMs;
            if (age >= 0 && age <= kKeyLifeMs) active = &cand;
        }
        if (active && !active->text.empty()) {
            int64_t remain = kKeyLifeMs - (srcMs - active->timeMs);
            float alpha = (remain < 350) ? std::clamp(static_cast<float>(remain) / 350.0f, 0.0f, 1.0f) : 1.0f;
            float fontSize = std::clamp(18.0f * uiScale, 12.0f, 34.0f);
            float capH = fontSize * 1.95f;
            ComPtr<IDWriteTextFormat> localFmt;
            IDWriteTextFormat* fmt = nullptr;
            if (cache && cache->osdFmt && cache->osdFmtSize) {
                if (!(*cache->osdFmt) || std::fabs(*cache->osdFmtSize - fontSize) > 0.05f) {
                    cache->osdFmt->Reset();
                    if (cache->osdLayout) cache->osdLayout->Reset();
                    if (SUCCEEDED(dwFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                              fontSize, L"zh-CN", cache->osdFmt->GetAddressOf())) && *cache->osdFmt) {
                        (*cache->osdFmt)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                        (*cache->osdFmt)->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        (*cache->osdFmt)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        *cache->osdFmtSize = fontSize;
                    }
                }
                fmt = cache->osdFmt->Get();
            } else if (SUCCEEDED(dwFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                             fontSize, L"zh-CN", localFmt.GetAddressOf())) && localFmt) {
                localFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                localFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                localFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                fmt = localFmt.Get();
            }
            if (fmt) {
                float capW = 120.0f * uiScale;
                if (cache && cache->osdLayout && cache->osdText && cache->osdCapW && cache->osdMaxW) {
                    if (!(*cache->osdLayout) || *cache->osdText != active->text || std::fabs(*cache->osdMaxW - fw) > 0.5f) {
                        cache->osdLayout->Reset();
                        *cache->osdText = active->text;
                        *cache->osdMaxW = fw;
                        *cache->osdCapW = capW;
                        if (SUCCEEDED(dwFactory->CreateTextLayout(active->text.c_str(), static_cast<UINT32>(active->text.size()),
                                                                  fmt, fw * 0.78f, capH, cache->osdLayout->GetAddressOf())) && *cache->osdLayout) {
                            DWRITE_TEXT_METRICS tm{};
                            if (SUCCEEDED((*cache->osdLayout)->GetMetrics(&tm))) {
                                *cache->osdCapW = std::clamp(tm.widthIncludingTrailingWhitespace + 30.0f * uiScale, 68.0f * uiScale, fw * 0.80f);
                            }
                        }
                    }
                    capW = *cache->osdCapW;
                } else {
                    ComPtr<IDWriteTextLayout> tl;
                    if (SUCCEEDED(dwFactory->CreateTextLayout(active->text.c_str(), static_cast<UINT32>(active->text.size()),
                                                              fmt, fw * 0.78f, capH, tl.GetAddressOf())) && tl) {
                        DWRITE_TEXT_METRICS tm{};
                        if (SUCCEEDED(tl->GetMetrics(&tm))) {
                            capW = std::clamp(tm.widthIncludingTrailingWhitespace + 30.0f * uiScale, 68.0f * uiScale, fw * 0.80f);
                        }
                    }
                }
                float bx0 = (dstRect.left + dstRect.right - capW) * 0.5f;
                float by1 = dstRect.bottom - std::max(14.0f, fh * 0.055f);
                D2D1_RECT_F box = D2D1::RectF(bx0, by1 - capH, bx0 + capW, by1);
                float rad = 9.0f * uiScale;
                br->SetColor(colorFromRGB(0x14161D, 0.88f * alpha));
                rt->FillRoundedRectangle(D2D1::RoundedRect(box, rad, rad), br);
                br->SetColor(colorFromRGB(0x38BDF8, 0.72f * alpha));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(box, rad, rad), br, 1.5f * uiScale);
                br->SetColor(colorFromRGB(0xF8FAFC, alpha));
                rt->DrawTextW(active->text.c_str(), static_cast<UINT32>(active->text.size()), fmt, box, br);
            }
        }
    }

    // 3) 独立摄像头画中画顶层叠层（不被运镜放大裁糊，支持 8 方位吸附 / 镜像 / 3 种形状 / 运镜微缩避让）
    if (proj.camOverlay.enabled && camBmp && camBmpW > 1.0f && camBmpH > 1.0f && d2dFactory) {
        const float camAsp = camBmpW / camBmpH;
        D2D1_RECT_F cr = computeCamOverlayRect(dstRect, proj.camOverlay, camAsp, cam.scale);
        const float cw = cr.right - cr.left;
        const float ch = cr.bottom - cr.top;
        const float rad = (proj.camOverlay.style == 2) ? (16.0f * uiScale) : (10.0f * uiScale);

        // 柔和底阴影提升悬浮层次
        D2D1_RECT_F shRc = D2D1::RectF(cr.left, cr.top + 3.0f * uiScale, cr.right, cr.bottom + 4.0f * uiScale);
        br->SetColor(colorFromRGB(0x000000, 0.34f));
        if (proj.camOverlay.style == 1) {
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F((shRc.left + shRc.right) * 0.5f, (shRc.top + shRc.bottom) * 0.5f),
                                          cw * 0.5f + 1.5f * uiScale, ch * 0.5f + 1.5f * uiScale), br);
        } else {
            rt->FillRoundedRectangle(D2D1::RoundedRect(shRc, rad, rad), br);
        }

        // 计算摄像头居中裁切源矩形（防止圆形/方形拉伸变形）
        const float dstAsp = cw / std::max(1.0f, ch);
        D2D1_RECT_F srcCam{ 0.0f, 0.0f, camBmpW, camBmpH };
        if (camAsp > dstAsp + 0.01f) {
            float keepW = camBmpH * dstAsp;
            srcCam.left = (camBmpW - keepW) * 0.5f;
            srcCam.right = srcCam.left + keepW;
        } else if (camAsp < dstAsp - 0.01f) {
            float keepH = camBmpW / dstAsp;
            srcCam.top = (camBmpH - keepH) * 0.5f;
            srcCam.bottom = srcCam.top + keepH;
        }

        auto sameRect = [](const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
            return std::fabs(a.left - b.left) < 0.05f && std::fabs(a.top - b.top) < 0.05f &&
                   std::fabs(a.right - b.right) < 0.05f && std::fabs(a.bottom - b.bottom) < 0.05f;
        };
        ComPtr<ID2D1Geometry> localClipGeo;
        ID2D1Geometry* clipGeo = nullptr;
        auto buildClipGeo = [&](ComPtr<ID2D1Geometry>& outGeo) {
            outGeo.Reset();
            if (proj.camOverlay.style == 1) {
                ComPtr<ID2D1EllipseGeometry> eg;
                d2dFactory->CreateEllipseGeometry(
                    D2D1::Ellipse(D2D1::Point2F((cr.left + cr.right) * 0.5f, (cr.top + cr.bottom) * 0.5f), cw * 0.5f, ch * 0.5f),
                    eg.GetAddressOf());
                outGeo = eg;
            } else {
                ComPtr<ID2D1RoundedRectangleGeometry> rg;
                d2dFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(cr, rad, rad), rg.GetAddressOf());
                outGeo = rg;
            }
        };
        if (cache && cache->camClipGeo && cache->camClipStyle && cache->camClipRect && cache->camClipRad) {
            if (!(*cache->camClipGeo) || *cache->camClipStyle != proj.camOverlay.style ||
                !sameRect(*cache->camClipRect, cr) || std::fabs(*cache->camClipRad - rad) > 0.05f) {
                buildClipGeo(*cache->camClipGeo);
                *cache->camClipStyle = proj.camOverlay.style;
                *cache->camClipRect = cr;
                *cache->camClipRad = rad;
            }
            clipGeo = cache->camClipGeo->Get();
        } else {
            buildClipGeo(localClipGeo);
            clipGeo = localClipGeo.Get();
        }

        if (clipGeo) {
            ComPtr<ID2D1Layer> localLayer;
            ID2D1Layer* layer = nullptr;
            if (cache && cache->camLayer) {
                if (!(*cache->camLayer)) rt->CreateLayer(nullptr, cache->camLayer->GetAddressOf());
                layer = cache->camLayer->Get();
            } else {
                rt->CreateLayer(nullptr, localLayer.GetAddressOf());
                layer = localLayer.Get();
            }
            if (layer) {
                rt->PushLayer(D2D1::LayerParameters(cr, clipGeo), layer);
                D2D1::Matrix3x2F oldXf{};
                rt->GetTransform(&oldXf);
                if (proj.camOverlay.mirror) {
                    D2D1_POINT_2F cPt{ (cr.left + cr.right) * 0.5f, (cr.top + cr.bottom) * 0.5f };
                    rt->SetTransform(D2D1::Matrix3x2F::Scale(-1.0f, 1.0f, cPt) * oldXf);
                }
                rt->DrawBitmap(camBmp, cr, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &srcCam);
                rt->SetTransform(oldXf);
                rt->PopLayer();
            }
        }

        // 干净亮边描框
        br->SetColor(colorFromRGB(0xE2E8F0, 0.72f));
        if (proj.camOverlay.style == 1) {
            rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F((cr.left + cr.right) * 0.5f, (cr.top + cr.bottom) * 0.5f), cw * 0.5f, ch * 0.5f),
                            br, 2.0f * uiScale);
        } else {
            rt->DrawRoundedRectangle(D2D1::RoundedRect(cr, rad, rad), br, 2.0f * uiScale);
        }
    }
}

} // namespace

void drawEditorOverlaysD2D(ID2D1RenderTarget* rt,
                           ID2D1Factory* d2dFactory,
                           IDWriteFactory* dwFactory,
                           const VideoEditProject& proj,
                           const CameraViewRect& cam,
                           int64_t srcMs,
                           const D2D1_RECT_F& dstRect,
                           ID2D1Bitmap* camBmp,
                           float camBmpW,
                           float camBmpH) {
    drawEditorOverlaysD2DImpl(rt, d2dFactory, dwFactory, proj, cam, srcMs, dstRect, camBmp, camBmpW, camBmpH, nullptr);
}

// ==================== GpuFrameCompositor ====================

void GpuFrameCompositor::OverlayD2dCache::reset() {
    camClipGeo.Reset();
    camLayer.Reset();
    osdLayout.Reset();
    osdFmt.Reset();
    brush.Reset();
    osdFmtSize = 0.0f;
    osdText.clear();
    osdCapW = 0.0f;
    osdMaxW = 0.0f;
    camClipStyle = -1;
    camClipRect = {};
    camClipRad = 0.0f;
}

void GpuFrameCompositor::GpuInputPipe::reset() {
    texW = texH = visW = visH = 0;
    lastFrameId = 0;
    d2dBmp.Reset();
    ovBgra.Reset();
    bgraTex.Reset();
    vp.Reset();
    vpEnum.Reset();
}

GpuFrameCompositor::GpuFrameCompositor() = default;
GpuFrameCompositor::~GpuFrameCompositor() { release(); }

bool GpuFrameCompositor::init(int outW, int outH) {
    release();
    if (outW < 32 || outH < 32) return false;

    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    bool hasVideoSupport = true;
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
        d3dDev_.ReleaseAndGetAddressOf(), nullptr, d3dCtx_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !d3dDev_) {
        hasVideoSupport = false;
        hr = D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
            d3dDev_.ReleaseAndGetAddressOf(), nullptr, d3dCtx_.ReleaseAndGetAddressOf());
        if (FAILED(hr) || !d3dDev_) return false;
    }
    if (hasVideoSupport) {
        ComPtr<ID3D10Multithread> mtLock;
        if (SUCCEEDED(d3dDev_.As(&mtLock)) && mtLock) mtLock->SetMultithreadProtected(TRUE);
    }

    D2D1_FACTORY_OPTIONS opts{};
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                           &opts, reinterpret_cast<void**>(d2dFactory_.ReleaseAndGetAddressOf()));
    if (FAILED(hr) || !d2dFactory_) { release(); return false; }

    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(d3dDev_.As(&dxgiDev)) || !dxgiDev) { release(); return false; }

    hr = d2dFactory_->CreateDevice(dxgiDev.Get(), d2dDev_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !d2dDev_) { release(); return false; }

    hr = d2dDev_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !dc_) { release(); return false; }
    dc_->SetDpi(96.0f, 96.0f);
    dc_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(dwFactory_.ReleaseAndGetAddressOf()));

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(outW);
    td.Height = static_cast<UINT>(outH);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(d3dDev_->CreateTexture2D(&td, nullptr, rtTex_.ReleaseAndGetAddressOf())) || !rtTex_) {
        release();
        return false;
    }

    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(d3dDev_->CreateTexture2D(&sd, nullptr, stagingTex_.ReleaseAndGetAddressOf())) || !stagingTex_) {
        release();
        return false;
    }

    ComPtr<IDXGISurface> surf;
    if (FAILED(rtTex_.As(&surf)) || !surf) { release(); return false; }

    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    if (FAILED(dc_->CreateBitmapFromDxgiSurface(surf.Get(), &bp, targetBmp_.ReleaseAndGetAddressOf())) || !targetBmp_) {
        release();
        return false;
    }
    dc_->SetTarget(targetBmp_.Get());

    outW_ = outW;
    outH_ = outH;
    ready_ = true;

    // 色彩往返自检 A（D2D 离屏 BGRA 读回）：
    // 用已知蓝青色 (R=40, G=140, B=220) 检测虚拟机/异常驱动是否把 BGRA/RGBA 通道反置或渲染损坏；
    // 若失败立即释放并退回纯 CPU 渲染路径，避免导出偏色发红。
    constexpr int kTestR = 40;
    constexpr int kTestG = 140;
    constexpr int kTestB = 220;
    auto checkBgraReadback = [&](int tol) -> bool {
        D3D11_BOX box{ 0, 0, 0, 16, 16, 1 };
        d3dCtx_->CopySubresourceRegion(stagingTex_.Get(), 0, 0, 0, 0, rtTex_.Get(), 0, &box);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(d3dCtx_->Map(stagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return false;
        }
        const uint8_t* px = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(8) * mapped.RowPitch + 8 * 4;
        const int b = px[0], g = px[1], r = px[2];
        d3dCtx_->Unmap(stagingTex_.Get(), 0);
        return std::abs(b - kTestB) <= tol && std::abs(g - kTestG) <= tol && std::abs(r - kTestR) <= tol;
    };

    dc_->BeginDraw();
    dc_->Clear(D2D1::ColorF(kTestR / 255.0f, kTestG / 255.0f, kTestB / 255.0f, 1.0f));
    if (FAILED(dc_->EndDraw()) || !checkBgraReadback(8)) {
        release();
        return false;
    }

    // 尝试初始化全 GPU 视频闭环（IMFDXGIDeviceManager + ID3D11VideoProcessor + NV12 环形池）。
    // 任意一步在老旧显卡/虚拟机上失败（含色彩往返自检异常）均静默降级（gpuVideoPipeReady_ = false），不影响原有 D2D 合成路径。
    if (hasVideoSupport && (outW & 1) == 0 && (outH & 1) == 0) {
        UINT resetToken = 0;
        const bool mgrOk = SUCCEEDED(MFCreateDXGIDeviceManager(&resetToken, dxgiMgr_.ReleaseAndGetAddressOf())) &&
                           dxgiMgr_ && SUCCEEDED(dxgiMgr_->ResetDevice(d3dDev_.Get(), resetToken));
        const bool vdOk = mgrOk && SUCCEEDED(d3dDev_.As(&vdev_)) && SUCCEEDED(d3dCtx_.As(&vctx_)) && vdev_ && vctx_;
        if (vdOk) {
            D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc{};
            vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
            vpDesc.InputWidth = static_cast<UINT>(outW);
            vpDesc.InputHeight = static_cast<UINT>(outH);
            vpDesc.OutputWidth = static_cast<UINT>(outW);
            vpDesc.OutputHeight = static_cast<UINT>(outH);
            vpDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

            bool pipeOk = SUCCEEDED(vdev_->CreateVideoProcessorEnumerator(&vpDesc, vpOutEnum_.ReleaseAndGetAddressOf())) &&
                          vpOutEnum_ &&
                          SUCCEEDED(vdev_->CreateVideoProcessor(vpOutEnum_.Get(), 0, vpOut_.ReleaseAndGetAddressOf())) &&
                          vpOut_;
            if (pipeOk) {
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
                ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                ivd.Texture2D.MipSlice = 0;
                ivd.Texture2D.ArraySlice = 0;
                pipeOk = SUCCEEDED(vdev_->CreateVideoProcessorInputView(rtTex_.Get(), vpOutEnum_.Get(), &ivd, ivRtBgra_.ReleaseAndGetAddressOf())) && ivRtBgra_;
            }
            if (pipeOk) {
                D3D11_TEXTURE2D_DESC nd{};
                nd.Width = static_cast<UINT>(outW);
                nd.Height = static_cast<UINT>(outH);
                nd.MipLevels = 1;
                nd.ArraySize = 1;
                nd.Format = DXGI_FORMAT_NV12;
                nd.SampleDesc.Count = 1;
                nd.Usage = D3D11_USAGE_DEFAULT;
                nd.BindFlags = D3D11_BIND_RENDER_TARGET;
                for (int i = 0; i < kNv12PoolSize && pipeOk; ++i) {
                    if (FAILED(d3dDev_->CreateTexture2D(&nd, nullptr, nv12OutPool_[i].ReleaseAndGetAddressOf())) || !nv12OutPool_[i]) {
                        pipeOk = false;
                        break;
                    }
                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    ovd.Texture2D.MipSlice = 0;
                    if (FAILED(vdev_->CreateVideoProcessorOutputView(nv12OutPool_[i].Get(), vpOutEnum_.Get(), &ovd, ovNv12Out_[i].ReleaseAndGetAddressOf())) || !ovNv12Out_[i]) {
                        pipeOk = false;
                    }
                }
            }
            if (pipeOk) {
                D3D11_TEXTURE2D_DESC nsd{};
                nsd.Width = static_cast<UINT>(outW);
                nsd.Height = static_cast<UINT>(outH);
                nsd.MipLevels = 1;
                nsd.ArraySize = 1;
                nsd.Format = DXGI_FORMAT_NV12;
                nsd.SampleDesc.Count = 1;
                nsd.Usage = D3D11_USAGE_STAGING;
                nsd.BindFlags = 0;
                nsd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                pipeOk = SUCCEEDED(d3dDev_->CreateTexture2D(&nsd, nullptr, nv12StagingTex_.ReleaseAndGetAddressOf())) && nv12StagingTex_;
            }
            if (pipeOk) {
                // 全片统一锁定 BT.601 Studio Range (16-235) <-> Full RGB (0-255)，与录屏、预览、CPU 回退严格一致
                D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgbCs{};
                rgbCs.Usage = 0;
                rgbCs.RGB_Range = 0;
                rgbCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
                D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuvCs{};
                yuvCs.Usage = 0;
                yuvCs.RGB_Range = 0;
                yuvCs.YCbCr_Matrix = 0u; // BT.601
                yuvCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
                vctx_->VideoProcessorSetStreamColorSpace(vpOut_.Get(), 0, &rgbCs);
                vctx_->VideoProcessorSetOutputColorSpace(vpOut_.Get(), &yuvCs);

                // 色彩往返自检 B（ID3D11VideoProcessor 双向 NV12<->BGRA 闭环校验）：
                // 虚拟机虚拟显卡（VMware/VirtualBox/Hyper-V 等）常在 VideoProcessorBlt 中返回 S_OK 但将 U/V 或 R/B 通道反置，
                // 导致运镜段整体发红变色；此处用上面已画好纯蓝青色 (R=40,G=140,B=220) 的 rtTex_ 做一次真实像素验算，
                // 正常物理显卡 BT.601 理论值 (Y=118,U=178,V=78) 误差 <= 8，通道互换误差高达 90+，容差 +-20 可稳定拦截通道反置/严重量程错乱且不误杀正常显卡。
                RECT outRc{ 0, 0, outW, outH };
                vctx_->VideoProcessorSetStreamSourceRect(vpOut_.Get(), 0, TRUE, &outRc);
                vctx_->VideoProcessorSetStreamDestRect(vpOut_.Get(), 0, TRUE, &outRc);
                vctx_->VideoProcessorSetOutputTargetRect(vpOut_.Get(), TRUE, &outRc);
                D3D11_VIDEO_PROCESSOR_STREAM outSt{};
                outSt.Enable = TRUE;
                outSt.pInputSurface = ivRtBgra_.Get();
                bool colorOk = SUCCEEDED(vctx_->VideoProcessorBlt(vpOut_.Get(), ovNv12Out_[0].Get(), 0, 1, &outSt));
                if (colorOk) {
                    d3dCtx_->CopyResource(nv12StagingTex_.Get(), nv12OutPool_[0].Get());
                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    if (SUCCEEDED(d3dCtx_->Map(nv12StagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                        const uint8_t* sp = static_cast<const uint8_t*>(mapped.pData);
                        const int yVal = sp[static_cast<size_t>(8) * mapped.RowPitch + 8];
                        const uint8_t* uvRow = sp + static_cast<size_t>(outH) * mapped.RowPitch + static_cast<size_t>(4) * mapped.RowPitch;
                        const int uVal = uvRow[8];
                        const int vVal = uvRow[9];
                        d3dCtx_->Unmap(nv12StagingTex_.Get(), 0);
                        colorOk = (std::abs(yVal - 118) <= 20 && std::abs(uVal - 178) <= 20 && std::abs(vVal - 78) <= 20);
                    } else {
                        colorOk = false;
                    }
                }
                if (colorOk) {
                    if (!ensureGpuInputPipe(srcGpuPipe_, outW, outH, outW, outH)) {
                        colorOk = false;
                    } else {
                        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
                        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                        ivd.Texture2D.MipSlice = 0;
                        ivd.Texture2D.ArraySlice = 0;
                        ComPtr<ID3D11VideoProcessorInputView> iv;
                        // 仅在驱动允许将 RENDER_TARGET NV12 纹理作为 InputView 时执行反向验色，避免因 BindFlags 差异误杀正常显卡
                        if (SUCCEEDED(vdev_->CreateVideoProcessorInputView(nv12OutPool_[0].Get(), srcGpuPipe_.vpEnum.Get(), &ivd, iv.GetAddressOf())) && iv) {
                            vctx_->VideoProcessorSetStreamSourceRect(srcGpuPipe_.vp.Get(), 0, TRUE, &outRc);
                            vctx_->VideoProcessorSetStreamDestRect(srcGpuPipe_.vp.Get(), 0, TRUE, &outRc);
                            vctx_->VideoProcessorSetOutputTargetRect(srcGpuPipe_.vp.Get(), TRUE, &outRc);
                            D3D11_VIDEO_PROCESSOR_STREAM inSt{};
                            inSt.Enable = TRUE;
                            inSt.pInputSurface = iv.Get();
                            if (FAILED(vctx_->VideoProcessorBlt(srcGpuPipe_.vp.Get(), srcGpuPipe_.ovBgra.Get(), 0, 1, &inSt))) {
                                colorOk = false;
                            } else {
                                dc_->BeginDraw();
                                dc_->Clear(colorFromRGB(0x000000));
                                D2D1_RECT_F rcF = D2D1::RectF(0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH));
                                dc_->DrawBitmap(srcGpuPipe_.d2dBmp.Get(), rcF, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &rcF);
                                if (FAILED(dc_->EndDraw()) || !checkBgraReadback(20)) {
                                    colorOk = false;
                                }
                            }
                        }
                        srcGpuPipe_.lastFrameId = 0;
                    }
                }
                if (colorOk) {
                    gpuVideoPipeReady_ = true;
                }
            }
        }
        if (!gpuVideoPipeReady_) {
            camGpuPipe_.reset();
            srcGpuPipe_.reset();
            nv12StagingTex_.Reset();
            for (int i = 0; i < kNv12PoolSize; ++i) {
                ovNv12Out_[i].Reset();
                nv12OutPool_[i].Reset();
            }
            ivRtBgra_.Reset();
            vpOut_.Reset();
            vpOutEnum_.Reset();
            vctx_.Reset();
            vdev_.Reset();
            dxgiMgr_.Reset();
        }
    }
    return true;
}

void GpuFrameCompositor::release() {
    ready_ = false;
    gpuVideoPipeReady_ = false;
    outW_ = outH_ = 0;
    srcBmpW_ = srcBmpH_ = 0;
    camBmpW_ = camBmpH_ = 0;
    lastSrcId_ = 0;
    lastCamId_ = 0;
    if (dc_) dc_->SetTarget(nullptr);
    overlayCache_.reset();
    camGpuPipe_.reset();
    srcGpuPipe_.reset();
    nv12StagingTex_.Reset();
    for (int i = 0; i < kNv12PoolSize; ++i) {
        ovNv12Out_[i].Reset();
        nv12OutPool_[i].Reset();
    }
    ivRtBgra_.Reset();
    vpOut_.Reset();
    vpOutEnum_.Reset();
    vctx_.Reset();
    vdev_.Reset();
    dxgiMgr_.Reset();
    camBmp_.Reset();
    srcBmp_.Reset();
    targetBmp_.Reset();
    dwFactory_.Reset();
    dc_.Reset();
    d2dDev_.Reset();
    d2dFactory_.Reset();
    stagingTex_.Reset();
    rtTex_.Reset();
    d3dCtx_.Reset();
    d3dDev_.Reset();
}

bool GpuFrameCompositor::composeFrame(const VideoEditProject& proj,
                                      const uint8_t* srcBgra, int srcW, int srcH,
                                      int64_t srcMs,
                                      const uint8_t* camBgra, int camW, int camH,
                                      std::vector<uint8_t>& outBgra,
                                      uint64_t srcFrameId,
                                      uint64_t camFrameId) {
    if (!ready_ || !dc_ || !srcBgra || srcW <= 0 || srcH <= 0) return false;

    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));

    if (!srcBmp_ || srcBmpW_ != srcW || srcBmpH_ != srcH) {
        srcBmp_.Reset();
        if (FAILED(dc_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(srcW), static_cast<UINT32>(srcH)),
                                     srcBgra, static_cast<UINT32>(srcW * 4), bp, srcBmp_.ReleaseAndGetAddressOf()))) {
            return false;
        }
        srcBmpW_ = srcW;
        srcBmpH_ = srcH;
        lastSrcId_ = srcFrameId;
    } else if (srcFrameId == 0 || srcFrameId != lastSrcId_) {
        D2D1_RECT_U u{ 0, 0, static_cast<UINT32>(srcW), static_cast<UINT32>(srcH) };
        srcBmp_->CopyFromMemory(&u, srcBgra, static_cast<UINT32>(srcW * 4));
        lastSrcId_ = srcFrameId;
    }

    ID2D1Bitmap* activeCamBmp = nullptr;
    if (proj.camOverlay.enabled && camBgra && camW > 0 && camH > 0) {
        if (!camBmp_ || camBmpW_ != camW || camBmpH_ != camH) {
            camBmp_.Reset();
            if (SUCCEEDED(dc_->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(camW), static_cast<UINT32>(camH)),
                                            camBgra, static_cast<UINT32>(camW * 4), bp, camBmp_.ReleaseAndGetAddressOf()))) {
                camBmpW_ = camW;
                camBmpH_ = camH;
                lastCamId_ = camFrameId;
            }
        } else if (camFrameId == 0 || camFrameId != lastCamId_) {
            D2D1_RECT_U u{ 0, 0, static_cast<UINT32>(camW), static_cast<UINT32>(camH) };
            camBmp_->CopyFromMemory(&u, camBgra, static_cast<UINT32>(camW * 4));
            lastCamId_ = camFrameId;
        }
        activeCamBmp = camBmp_.Get();
    }

    const D2D1_RECT_F dstRect = D2D1::RectF(0.0f, 0.0f, static_cast<float>(outW_), static_cast<float>(outH_));
    CameraViewRect cam = evaluateCameraAtSourceMs(proj, srcMs);

    dc_->BeginDraw();
    dc_->Clear(colorFromRGB(0x000000));

    // GPU 硬件渲染主画面（开启运动模糊且镜头正在平移/缩放时，5-tap 时间偏移硬件混合实现高速定向模糊）
    const float blurAmt = zoomMotionBlurAt(proj, srcMs);
    bool didGpuBlur = false;
    if (blurAmt > 0.02f && !proj.zooms.empty()) {
        const int64_t stepMs = std::max<int64_t>(12, 1000 / std::clamp(proj.sourceFps, 24, 60));
        CameraViewRect prevCam = evaluateCameraAtSourceMs(proj, std::max<int64_t>(0, srcMs - stepMs));
        float dCenter = std::hypot((cam.srcLeft + cam.srcRight - prevCam.srcLeft - prevCam.srcRight) * 0.5f,
                                   (cam.srcTop + cam.srcBottom - prevCam.srcTop - prevCam.srcBottom) * 0.5f);
        float dScale = std::fabs(cam.scale - prevCam.scale);
        if (dCenter > 0.0025f || dScale > 0.012f) {
            didGpuBlur = true;
            constexpr int kTaps = 5;
            for (int k = 0; k < kTaps; ++k) {
                float frac = (static_cast<float>(k) / static_cast<float>(kTaps - 1) - 0.5f) * (0.9f * blurAmt);
                int64_t tMs = std::clamp<int64_t>(srcMs + static_cast<int64_t>(std::llround(frac * static_cast<float>(stepMs) * 2.2f)),
                                                  0, proj.sourceDurationMs);
                CameraViewRect subCam = evaluateCameraAtSourceMs(proj, tMs);
                D2D1_RECT_F sr = D2D1::RectF(subCam.srcLeft * srcW, subCam.srcTop * srcH,
                                             subCam.srcRight * srcW, subCam.srcBottom * srcH);
                float alpha = (k == 0) ? 1.0f : (1.0f / static_cast<float>(k + 1));
                dc_->DrawBitmap(srcBmp_.Get(), dstRect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &sr);
            }
        }
    }
    if (!didGpuBlur) {
        D2D1_RECT_F sr = D2D1::RectF(cam.srcLeft * srcW, cam.srcTop * srcH,
                                     cam.srcRight * srcW, cam.srcBottom * srcH);
        dc_->DrawBitmap(srcBmp_.Get(), dstRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &sr);
    }

    // 复用与剪辑预览 100% 一致的 D2D 叠加层绘制（点击波纹 + 按键 OSD + 独立摄像头画中画）
    OverlayDrawCacheRef cacheRef{
        &overlayCache_.brush, &overlayCache_.osdFmt, &overlayCache_.osdFmtSize,
        &overlayCache_.osdLayout, &overlayCache_.osdText, &overlayCache_.osdCapW, &overlayCache_.osdMaxW,
        &overlayCache_.camLayer, &overlayCache_.camClipGeo, &overlayCache_.camClipStyle,
        &overlayCache_.camClipRect, &overlayCache_.camClipRad
    };
    drawEditorOverlaysD2DImpl(dc_.Get(), d2dFactory_.Get(), dwFactory_.Get(),
                              proj, cam, srcMs, dstRect,
                              activeCamBmp, static_cast<float>(camBmpW_), static_cast<float>(camBmpH_), &cacheRef);

    HRESULT hr = dc_->EndDraw();
    if (FAILED(hr)) return false;

    d3dCtx_->CopyResource(stagingTex_.Get(), rtTex_.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3dCtx_->Map(stagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(outW_) * 4;
    outBgra.resize(rowBytes * static_cast<size_t>(outH_));
    const uint8_t* sp = static_cast<const uint8_t*>(mapped.pData);
    // 只做行拷贝：下游 BGRA->NV12 与 GIF 索引化均不使用 Alpha 通道，
    // 原先逐像素写 255 的循环是每帧 outW*outH 次无意义运算，直接删除（1080p 每帧省 207 万次迭代）。
    for (int y = 0; y < outH_; ++y) {
        std::memcpy(outBgra.data() + static_cast<size_t>(y) * rowBytes,
                    sp + static_cast<size_t>(y) * mapped.RowPitch, rowBytes);
    }
    d3dCtx_->Unmap(stagingTex_.Get(), 0);
    return true;
}

bool GpuFrameCompositor::ensureGpuInputPipe(GpuInputPipe& pipe, int texW, int texH, int visW, int visH) {
    if (!vdev_ || !vctx_ || !dc_ || texW <= 0 || texH <= 0 || visW <= 0 || visH <= 0) return false;
    if (pipe.vp && pipe.bgraTex && pipe.ovBgra && pipe.d2dBmp &&
        pipe.texW == texW && pipe.texH == texH && pipe.visW == visW && pipe.visH == visH) {
        return true;
    }
    pipe.reset();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc{};
    vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    vpDesc.InputWidth = static_cast<UINT>(texW);
    vpDesc.InputHeight = static_cast<UINT>(texH);
    vpDesc.OutputWidth = static_cast<UINT>(visW);
    vpDesc.OutputHeight = static_cast<UINT>(visH);
    vpDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    if (FAILED(vdev_->CreateVideoProcessorEnumerator(&vpDesc, pipe.vpEnum.ReleaseAndGetAddressOf())) || !pipe.vpEnum ||
        FAILED(vdev_->CreateVideoProcessor(pipe.vpEnum.Get(), 0, pipe.vp.ReleaseAndGetAddressOf())) || !pipe.vp) {
        pipe.reset();
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(visW);
    td.Height = static_cast<UINT>(visH);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(d3dDev_->CreateTexture2D(&td, nullptr, pipe.bgraTex.ReleaseAndGetAddressOf())) || !pipe.bgraTex) {
        pipe.reset();
        return false;
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ovd.Texture2D.MipSlice = 0;
    if (FAILED(vdev_->CreateVideoProcessorOutputView(pipe.bgraTex.Get(), pipe.vpEnum.Get(), &ovd, pipe.ovBgra.ReleaseAndGetAddressOf())) || !pipe.ovBgra) {
        pipe.reset();
        return false;
    }

    ComPtr<IDXGISurface> surf;
    if (FAILED(pipe.bgraTex.As(&surf)) || !surf) {
        pipe.reset();
        return false;
    }
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    if (FAILED(dc_->CreateBitmapFromDxgiSurface(surf.Get(), &bp, pipe.d2dBmp.ReleaseAndGetAddressOf())) || !pipe.d2dBmp) {
        pipe.reset();
        return false;
    }

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuvCs{};
    yuvCs.Usage = 0;
    yuvCs.RGB_Range = 0;
    yuvCs.YCbCr_Matrix = 0u; // BT.601，与 vpOut_/录屏/预览严格配对
    yuvCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgbCs{};
    rgbCs.Usage = 0;
    rgbCs.RGB_Range = 0;
    rgbCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    vctx_->VideoProcessorSetStreamColorSpace(pipe.vp.Get(), 0, &yuvCs);
    vctx_->VideoProcessorSetOutputColorSpace(pipe.vp.Get(), &rgbCs);

    pipe.texW = texW;
    pipe.texH = texH;
    pipe.visW = visW;
    pipe.visH = visH;
    return true;
}

bool GpuFrameCompositor::composeGpuToNv12Texture(const VideoEditProject& proj,
                                                 ID3D11Texture2D* srcNv12Tex, UINT srcSubIdx, int srcW, int srcH,
                                                 int64_t srcMs,
                                                 ID3D11Texture2D* camNv12Tex, UINT camSubIdx, int camW, int camH,
                                                 bool isStaticFullFrame,
                                                 int outPoolSlot,
                                                 uint64_t srcFrameId,
                                                 uint64_t camFrameId) {
    if (!gpuVideoPipeReady_ || !srcNv12Tex || srcW <= 0 || srcH <= 0 ||
        outPoolSlot < 0 || outPoolSlot >= kNv12PoolSize || !nv12OutPool_[outPoolSlot]) {
        return false;
    }

    D3D11_TEXTURE2D_DESC srcDesc{};
    srcNv12Tex->GetDesc(&srcDesc);

    // 静态全幅帧且源输出完全同尺寸单切片纹理：直接整张 CopyResource 零转换透传；
    // 若源纹理带 16px 对齐 padding 或纹理数组切片，避免在部分老旧驱动上对 NV12 做 partial box 拷贝，
    // 改走下方带 HRESULT 校验的硬件 VideoProcessor 路径（跳过 D2D 绘制，仅 ~0.3ms 且严格 601 闭合）。
    if (isStaticFullFrame && srcW == outW_ && srcH == outH_ &&
        srcDesc.Format == DXGI_FORMAT_NV12 &&
        static_cast<int>(srcDesc.Width) == outW_ && static_cast<int>(srcDesc.Height) == outH_ &&
        srcDesc.ArraySize == 1 && srcSubIdx == 0) {
        d3dCtx_->CopyResource(nv12OutPool_[outPoolSlot].Get(), srcNv12Tex);
        return true;
    }

    if (!ensureGpuInputPipe(srcGpuPipe_, static_cast<int>(srcDesc.Width), static_cast<int>(srcDesc.Height), srcW, srcH)) {
        gpuVideoPipeReady_ = false;
        return false;
    }

    if (srcFrameId == 0 || srcFrameId != srcGpuPipe_.lastFrameId) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = srcSubIdx;
        ComPtr<ID3D11VideoProcessorInputView> iv;
        if (FAILED(vdev_->CreateVideoProcessorInputView(srcNv12Tex, srcGpuPipe_.vpEnum.Get(), &ivd, iv.GetAddressOf())) || !iv) {
            return false;
        }
        RECT rc{ 0, 0, srcW, srcH };
        vctx_->VideoProcessorSetStreamSourceRect(srcGpuPipe_.vp.Get(), 0, TRUE, &rc);
        vctx_->VideoProcessorSetStreamDestRect(srcGpuPipe_.vp.Get(), 0, TRUE, &rc);
        vctx_->VideoProcessorSetOutputTargetRect(srcGpuPipe_.vp.Get(), TRUE, &rc);
        D3D11_VIDEO_PROCESSOR_STREAM st{};
        st.Enable = TRUE;
        st.pInputSurface = iv.Get();
        if (FAILED(vctx_->VideoProcessorBlt(srcGpuPipe_.vp.Get(), srcGpuPipe_.ovBgra.Get(), 0, 1, &st))) {
            return false;
        }
        srcGpuPipe_.lastFrameId = srcFrameId;
    }

    ID2D1Bitmap* activeCamBmp = nullptr;
    if (proj.camOverlay.enabled && camNv12Tex && camW > 0 && camH > 0) {
        D3D11_TEXTURE2D_DESC camDesc{};
        camNv12Tex->GetDesc(&camDesc);
        if (!ensureGpuInputPipe(camGpuPipe_, static_cast<int>(camDesc.Width), static_cast<int>(camDesc.Height), camW, camH)) {
            gpuVideoPipeReady_ = false;
            return false;
        }
        if (camFrameId == 0 || camFrameId != camGpuPipe_.lastFrameId) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            ivd.Texture2D.ArraySlice = camSubIdx;
            ComPtr<ID3D11VideoProcessorInputView> iv;
            if (FAILED(vdev_->CreateVideoProcessorInputView(camNv12Tex, camGpuPipe_.vpEnum.Get(), &ivd, iv.GetAddressOf())) || !iv) {
                return false;
            }
            RECT rc{ 0, 0, camW, camH };
            vctx_->VideoProcessorSetStreamSourceRect(camGpuPipe_.vp.Get(), 0, TRUE, &rc);
            vctx_->VideoProcessorSetStreamDestRect(camGpuPipe_.vp.Get(), 0, TRUE, &rc);
            vctx_->VideoProcessorSetOutputTargetRect(camGpuPipe_.vp.Get(), TRUE, &rc);
            D3D11_VIDEO_PROCESSOR_STREAM st{};
            st.Enable = TRUE;
            st.pInputSurface = iv.Get();
            if (FAILED(vctx_->VideoProcessorBlt(camGpuPipe_.vp.Get(), camGpuPipe_.ovBgra.Get(), 0, 1, &st))) {
                return false;
            }
            camGpuPipe_.lastFrameId = camFrameId;
        }
        activeCamBmp = camGpuPipe_.d2dBmp.Get();
    }

    const D2D1_RECT_F dstRect = D2D1::RectF(0.0f, 0.0f, static_cast<float>(outW_), static_cast<float>(outH_));
    CameraViewRect cam = evaluateCameraAtSourceMs(proj, srcMs);

    dc_->BeginDraw();
    dc_->Clear(colorFromRGB(0x000000));

    const float blurAmt = zoomMotionBlurAt(proj, srcMs);
    bool didGpuBlur = false;
    if (blurAmt > 0.02f && !proj.zooms.empty()) {
        const int64_t stepMs = std::max<int64_t>(12, 1000 / std::clamp(proj.sourceFps, 24, 60));
        CameraViewRect prevCam = evaluateCameraAtSourceMs(proj, std::max<int64_t>(0, srcMs - stepMs));
        float dCenter = std::hypot((cam.srcLeft + cam.srcRight - prevCam.srcLeft - prevCam.srcRight) * 0.5f,
                                   (cam.srcTop + cam.srcBottom - prevCam.srcTop - prevCam.srcBottom) * 0.5f);
        float dScale = std::fabs(cam.scale - prevCam.scale);
        if (dCenter > 0.0025f || dScale > 0.012f) {
            didGpuBlur = true;
            constexpr int kTaps = 5;
            for (int k = 0; k < kTaps; ++k) {
                float frac = (static_cast<float>(k) / static_cast<float>(kTaps - 1) - 0.5f) * (0.9f * blurAmt);
                int64_t tMs = std::clamp<int64_t>(srcMs + static_cast<int64_t>(std::llround(frac * static_cast<float>(stepMs) * 2.2f)),
                                                  0, proj.sourceDurationMs);
                CameraViewRect subCam = evaluateCameraAtSourceMs(proj, tMs);
                D2D1_RECT_F sr = D2D1::RectF(subCam.srcLeft * srcW, subCam.srcTop * srcH,
                                             subCam.srcRight * srcW, subCam.srcBottom * srcH);
                float alpha = (k == 0) ? 1.0f : (1.0f / static_cast<float>(k + 1));
                dc_->DrawBitmap(srcGpuPipe_.d2dBmp.Get(), dstRect, alpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &sr);
            }
        }
    }
    if (!didGpuBlur) {
        D2D1_RECT_F sr = D2D1::RectF(cam.srcLeft * srcW, cam.srcTop * srcH,
                                     cam.srcRight * srcW, cam.srcBottom * srcH);
        dc_->DrawBitmap(srcGpuPipe_.d2dBmp.Get(), dstRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &sr);
    }

    OverlayDrawCacheRef cacheRef{
        &overlayCache_.brush, &overlayCache_.osdFmt, &overlayCache_.osdFmtSize,
        &overlayCache_.osdLayout, &overlayCache_.osdText, &overlayCache_.osdCapW, &overlayCache_.osdMaxW,
        &overlayCache_.camLayer, &overlayCache_.camClipGeo, &overlayCache_.camClipStyle,
        &overlayCache_.camClipRect, &overlayCache_.camClipRad
    };
    drawEditorOverlaysD2DImpl(dc_.Get(), d2dFactory_.Get(), dwFactory_.Get(),
                              proj, cam, srcMs, dstRect,
                              activeCamBmp, static_cast<float>(camW), static_cast<float>(camH), &cacheRef);

    if (FAILED(dc_->EndDraw())) return false;

    RECT outRc{ 0, 0, outW_, outH_ };
    vctx_->VideoProcessorSetStreamSourceRect(vpOut_.Get(), 0, TRUE, &outRc);
    vctx_->VideoProcessorSetStreamDestRect(vpOut_.Get(), 0, TRUE, &outRc);
    vctx_->VideoProcessorSetOutputTargetRect(vpOut_.Get(), TRUE, &outRc);
    D3D11_VIDEO_PROCESSOR_STREAM outSt{};
    outSt.Enable = TRUE;
    outSt.pInputSurface = ivRtBgra_.Get();
    return SUCCEEDED(vctx_->VideoProcessorBlt(vpOut_.Get(), ovNv12Out_[outPoolSlot].Get(), 0, 1, &outSt));
}

bool GpuFrameCompositor::readbackNv12Pool(int outPoolSlot, uint8_t* dstNv12, size_t dstBytes) {
    if (!gpuVideoPipeReady_ || !dstNv12 || !nv12StagingTex_ ||
        outPoolSlot < 0 || outPoolSlot >= kNv12PoolSize || !nv12OutPool_[outPoolSlot]) {
        return false;
    }
    const size_t yBytes = static_cast<size_t>(outW_) * static_cast<size_t>(outH_);
    if (dstBytes < yBytes + yBytes / 2) return false;

    d3dCtx_->CopyResource(nv12StagingTex_.Get(), nv12OutPool_[outPoolSlot].Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(d3dCtx_->Map(nv12StagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    const uint8_t* sp = static_cast<const uint8_t*>(mapped.pData);
    for (int y = 0; y < outH_; ++y) {
        std::memcpy(dstNv12 + static_cast<size_t>(y) * outW_,
                    sp + static_cast<size_t>(y) * mapped.RowPitch, static_cast<size_t>(outW_));
    }
    const uint8_t* uvSrc = sp + static_cast<size_t>(mapped.RowPitch) * static_cast<size_t>(outH_);
    uint8_t* uvDst = dstNv12 + yBytes;
    for (int y = 0; y < outH_ / 2; ++y) {
        std::memcpy(uvDst + static_cast<size_t>(y) * outW_,
                    uvSrc + static_cast<size_t>(y) * mapped.RowPitch, static_cast<size_t>(outW_));
    }
    d3dCtx_->Unmap(nv12StagingTex_.Get(), 0);
    return true;
}

// ==================== 阶段 0 只读诊断探针：--gpu-pipe-probe=<mp4> ====================

int runGpuPipeProbeCli(const std::wstring& cmdLine) {
    constexpr wchar_t kPrefix[] = L"--gpu-pipe-probe=";
    size_t pos = cmdLine.find(kPrefix);
    if (pos == std::wstring::npos) {
        std::printf("GPU-PROBE ERROR: missing --gpu-pipe-probe=<mp4>\n");
        return 2;
    }
    pos += wcslen(kPrefix);
    std::wstring path;
    if (pos < cmdLine.size() && cmdLine[pos] == L'"') {
        const size_t end = cmdLine.find(L'"', pos + 1);
        path = (end == std::wstring::npos) ? cmdLine.substr(pos + 1) : cmdLine.substr(pos + 1, end - pos - 1);
    } else {
        const size_t end = cmdLine.find_first_of(L" \t", pos);
        path = (end == std::wstring::npos) ? cmdLine.substr(pos) : cmdLine.substr(pos, end - pos);
    }
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::printf("GPU-PROBE ERROR: MFStartup failed\n");
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 3;
    }

    LARGE_INTEGER fq{};
    QueryPerformanceFrequency(&fq);
    auto nowMs = [&]() -> double {
        LARGE_INTEGER c{};
        QueryPerformanceCounter(&c);
        return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(fq.QuadPart);
    };

    // 1) 创建带 VIDEO_SUPPORT + BGRA_SUPPORT + 多线程保护的 D3D11 设备与 DXGI DeviceManager
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
                                   dev.GetAddressOf(), nullptr, ctx.GetAddressOf());
    if (FAILED(hr) || !dev || !ctx) {
        std::printf("GPU-PROBE ERROR: D3D11CreateDevice(VIDEO_SUPPORT) hr=0x%08lx\n", static_cast<unsigned long>(hr));
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 4;
    }
    ComPtr<ID3D10Multithread> mtLock;
    if (SUCCEEDED(dev.As(&mtLock)) && mtLock) mtLock->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice> dxgiDev;
    if (SUCCEEDED(dev.As(&dxgiDev)) && dxgiDev) {
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgiDev->GetAdapter(adapter.GetAddressOf())) && adapter) {
            DXGI_ADAPTER_DESC ad{};
            if (SUCCEEDED(adapter->GetDesc(&ad))) {
                std::printf("GPU-PROBE adapter=%ls vram=%lluMB\n",
                            ad.Description, static_cast<unsigned long long>(ad.DedicatedVideoMemory / (1024ULL * 1024ULL)));
            }
        }
    }

    UINT resetToken = 0;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    if (FAILED(MFCreateDXGIDeviceManager(&resetToken, dxgiMgr.GetAddressOf())) || !dxgiMgr ||
        FAILED(dxgiMgr->ResetDevice(dev.Get(), resetToken))) {
        std::printf("GPU-PROBE ERROR: MFCreateDXGIDeviceManager failed\n");
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 5;
    }

    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    if (FAILED(dev.As(&vdev)) || FAILED(ctx.As(&vctx)) || !vdev || !vctx) {
        std::printf("GPU-PROBE ERROR: ID3D11VideoDevice/Context unavailable\n");
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 6;
    }

    // 工具：读取任意 NV12 D3D11Texture2D 到紧凑内存 (w*h*3/2)
    auto readbackNv12 = [&](ID3D11Texture2D* tex, UINT subIdx, int w, int h,
                            ID3D11Texture2D* stg, std::vector<uint8_t>& out) -> bool {
        D3D11_BOX box{ 0, 0, 0, static_cast<UINT>(w), static_cast<UINT>(h), 1 };
        ctx->CopySubresourceRegion(stg, 0, 0, 0, 0, tex, subIdx, &box);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return false;
        const size_t yBytes = static_cast<size_t>(w) * static_cast<size_t>(h);
        out.resize(yBytes + yBytes / 2);
        const uint8_t* sp = static_cast<const uint8_t*>(m.pData);
        for (int y = 0; y < h; ++y) {
            std::memcpy(out.data() + static_cast<size_t>(y) * w, sp + static_cast<size_t>(y) * m.RowPitch, static_cast<size_t>(w));
        }
        const uint8_t* uvSrc = sp + static_cast<size_t>(m.RowPitch) * static_cast<size_t>(h);
        uint8_t* uvDst = out.data() + yBytes;
        for (int y = 0; y < h / 2; ++y) {
            std::memcpy(uvDst + static_cast<size_t>(y) * w, uvSrc + static_cast<size_t>(y) * m.RowPitch, static_cast<size_t>(w));
        }
        ctx->Unmap(stg, 0);
        return true;
    };

    auto readbackBgra = [&](ID3D11Texture2D* tex, int w, int h,
                            ID3D11Texture2D* stg, std::vector<uint8_t>& out) -> bool {
        ctx->CopyResource(stg, tex);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx->Map(stg, 0, D3D11_MAP_READ, 0, &m)) || !m.pData) return false;
        const size_t rowBytes = static_cast<size_t>(w) * 4;
        out.resize(rowBytes * static_cast<size_t>(h));
        const uint8_t* sp = static_cast<const uint8_t*>(m.pData);
        for (int y = 0; y < h; ++y) {
            std::memcpy(out.data() + static_cast<size_t>(y) * rowBytes, sp + static_cast<size_t>(y) * m.RowPitch, rowBytes);
        }
        ctx->Unmap(stg, 0);
        return true;
    };

    // 打开 GPU 硬解 SourceReader (NV12)
    auto openGpuReader = [&](ComPtr<IMFSourceReader>& sr, int& visW, int& visH, int& fps) -> bool {
        ComPtr<IMFAttributes> attr;
        MFCreateAttributes(attr.GetAddressOf(), 3);
        attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attr->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, dxgiMgr.Get());
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), attr.Get(), sr.ReleaseAndGetAddressOf())) || !sr) return false;
        sr->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(sr->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE))) return false;
        ComPtr<IMFMediaType> nativeMt;
        if (SUCCEEDED(sr->GetNativeMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, nativeMt.GetAddressOf())) && nativeMt) {
            UINT32 nw = 0, nh = 0, fn = 30, fd = 1;
            if (SUCCEEDED(MFGetAttributeSize(nativeMt.Get(), MF_MT_FRAME_SIZE, &nw, &nh))) {
                visW = static_cast<int>(nw);
                visH = static_cast<int>(nh);
            }
            if (SUCCEEDED(MFGetAttributeRatio(nativeMt.Get(), MF_MT_FRAME_RATE, &fn, &fd)) && fd > 0 && fn > 0) {
                fps = std::clamp(static_cast<int>(std::lround(static_cast<double>(fn) / fd)), 24, 120);
            }
        }
        ComPtr<IMFMediaType> mt;
        MFCreateMediaType(mt.GetAddressOf());
        mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        return SUCCEEDED(sr->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, mt.Get()));
    };

    int W = 0, H = 0, fps = 30;
    ComPtr<IMFSourceReader> sr;
    if (!openGpuReader(sr, W, H, fps) || W <= 0 || H <= 0) {
        std::printf("GPU-PROBE ERROR: openGpuReader failed\n");
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 7;
    }
    std::printf("GPU-PROBE source=%dx%d@%dfps\n", W, H, fps);

    // 准备纹理资源：bgraSrcTex(VP 输出) -> D2D -> bgraRtTex -> VP -> nv12OutTex[3] + Staging
    auto makeTex = [&](UINT w, UINT h, DXGI_FORMAT fmt, D3D11_USAGE usage, UINT bind, UINT cpu) -> ComPtr<ID3D11Texture2D> {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = usage;
        td.BindFlags = bind;
        td.CPUAccessFlags = cpu;
        ComPtr<ID3D11Texture2D> t;
        dev->CreateTexture2D(&td, nullptr, t.GetAddressOf());
        return t;
    };

    auto bgraSrcTex = makeTex(W, H, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    auto bgraRtTex  = makeTex(W, H, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0);
    auto bgraStg    = makeTex(W, H, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    auto nv12Stg    = makeTex(W, H, DXGI_FORMAT_NV12, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    ComPtr<ID3D11Texture2D> nv12OutPool[3];
    for (int i = 0; i < 3; ++i) {
        nv12OutPool[i] = makeTex(W, H, DXGI_FORMAT_NV12, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
    }

    // 创建 D2D 上下文绑定 bgraSrcTex 与 bgraRtTex
    ComPtr<ID2D1Factory1> d2dFac;
    ComPtr<ID2D1Device> d2dDev;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1Bitmap1> d2dSrcBmp, d2dTargetBmp;
    D2D1_FACTORY_OPTIONS fopt{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &fopt, reinterpret_cast<void**>(d2dFac.GetAddressOf()));
    d2dFac->CreateDevice(dxgiDev.Get(), d2dDev.GetAddressOf());
    d2dDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, dc.GetAddressOf());
    dc->SetDpi(96.0f, 96.0f);
    dc->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    {
        ComPtr<IDXGISurface> s0, s1;
        bgraSrcTex.As(&s0);
        bgraRtTex.As(&s1);
        D2D1_BITMAP_PROPERTIES1 bpSrc = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        D2D1_BITMAP_PROPERTIES1 bpDst = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        dc->CreateBitmapFromDxgiSurface(s0.Get(), &bpSrc, d2dSrcBmp.GetAddressOf());
        dc->CreateBitmapFromDxgiSurface(s1.Get(), &bpDst, d2dTargetBmp.GetAddressOf());
        dc->SetTarget(d2dTargetBmp.Get());
    }

    // 创建 VideoProcessorEnumerator 与两个 VideoProcessor（NV12->BGRA 与 BGRA->NV12）
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC vpDesc{};
    vpDesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    vpDesc.InputWidth = static_cast<UINT>(W);
    vpDesc.InputHeight = static_cast<UINT>(H);
    vpDesc.OutputWidth = static_cast<UINT>(W);
    vpDesc.OutputHeight = static_cast<UINT>(H);
    vpDesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum;
    ComPtr<ID3D11VideoProcessor> vpIn, vpOut;
    if (FAILED(vdev->CreateVideoProcessorEnumerator(&vpDesc, vpEnum.GetAddressOf())) || !vpEnum ||
        FAILED(vdev->CreateVideoProcessor(vpEnum.Get(), 0, vpIn.GetAddressOf())) ||
        FAILED(vdev->CreateVideoProcessor(vpEnum.Get(), 0, vpOut.GetAddressOf()))) {
        std::printf("GPU-PROBE ERROR: CreateVideoProcessor failed\n");
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 8;
    }

    // 预创建静态 OutputView / InputView
    auto makeOutView = [&](ID3D11Texture2D* tex) -> ComPtr<ID3D11VideoProcessorOutputView> {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC d{};
        d.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = 0;
        ComPtr<ID3D11VideoProcessorOutputView> v;
        vdev->CreateVideoProcessorOutputView(tex, vpEnum.Get(), &d, v.GetAddressOf());
        return v;
    };
    auto makeInView = [&](ID3D11Texture2D* tex, UINT subIdx) -> ComPtr<ID3D11VideoProcessorInputView> {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC d{};
        d.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = 0;
        d.Texture2D.ArraySlice = subIdx;
        ComPtr<ID3D11VideoProcessorInputView> v;
        vdev->CreateVideoProcessorInputView(tex, vpEnum.Get(), &d, v.GetAddressOf());
        return v;
    };

    auto ovBgraSrc = makeOutView(bgraSrcTex.Get());
    auto ivBgraRt  = makeInView(bgraRtTex.Get(), 0);
    ComPtr<ID3D11VideoProcessorOutputView> ovNv12Out[3];
    for (int i = 0; i < 3; ++i) ovNv12Out[i] = makeOutView(nv12OutPool[i].Get());
    if (!ovBgraSrc || !ivBgraRt || !ovNv12Out[0]) {
        std::printf("GPU-PROBE ERROR: CreateVideoProcessorViews failed\n");
        MFShutdown();
        if (SUCCEEDED(coHr)) CoUninitialize();
        return 9;
    }

    auto setVpColors = [&](int cfgMode) {
        // 0=默认(不调用), 1=BT.601 Studio(16-235)<->Full RGB, 2=BT.709 Studio(16-235)<->Full RGB
        if (cfgMode == 0) return;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE yuvCs{};
        yuvCs.Usage = 0; // playback
        yuvCs.RGB_Range = 0;
        yuvCs.YCbCr_Matrix = (cfgMode == 2) ? 1u : 0u; // 0=BT.601, 1=BT.709
        yuvCs.YCbCr_xvYCC = 0;
        yuvCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE rgbCs{};
        rgbCs.Usage = 0;
        rgbCs.RGB_Range = 0; // Full 0-255
        rgbCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;

        vctx->VideoProcessorSetStreamColorSpace(vpIn.Get(), 0, &yuvCs);
        vctx->VideoProcessorSetOutputColorSpace(vpIn.Get(), &rgbCs);
        vctx->VideoProcessorSetStreamColorSpace(vpOut.Get(), 0, &rgbCs);
        vctx->VideoProcessorSetOutputColorSpace(vpOut.Get(), &yuvCs);
    };

    auto runVpIn = [&](ID3D11Texture2D* srcNv12, UINT subIdx) -> bool {
        auto iv = makeInView(srcNv12, subIdx);
        if (!iv) return false;
        RECT rc{ 0, 0, W, H };
        vctx->VideoProcessorSetStreamSourceRect(vpIn.Get(), 0, TRUE, &rc);
        vctx->VideoProcessorSetStreamDestRect(vpIn.Get(), 0, TRUE, &rc);
        vctx->VideoProcessorSetOutputTargetRect(vpIn.Get(), TRUE, &rc);
        D3D11_VIDEO_PROCESSOR_STREAM st{};
        st.Enable = TRUE;
        st.pInputSurface = iv.Get();
        return SUCCEEDED(vctx->VideoProcessorBlt(vpIn.Get(), ovBgraSrc.Get(), 0, 1, &st));
    };

    auto runD2dPass = [&]() -> bool {
        dc->BeginDraw();
        const D2D1_RECT_F r = D2D1::RectF(0.0f, 0.0f, static_cast<float>(W), static_cast<float>(H));
        dc->DrawBitmap(d2dSrcBmp.Get(), r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &r);
        return SUCCEEDED(dc->EndDraw());
    };

    auto runVpOut = [&](int poolIdx) -> bool {
        RECT rc{ 0, 0, W, H };
        vctx->VideoProcessorSetStreamSourceRect(vpOut.Get(), 0, TRUE, &rc);
        vctx->VideoProcessorSetStreamDestRect(vpOut.Get(), 0, TRUE, &rc);
        vctx->VideoProcessorSetOutputTargetRect(vpOut.Get(), TRUE, &rc);
        D3D11_VIDEO_PROCESSOR_STREAM st{};
        st.Enable = TRUE;
        st.pInputSurface = ivBgraRt.Get();
        return SUCCEEDED(vctx->VideoProcessorBlt(vpOut.Get(), ovNv12Out[poolIdx].Get(), 0, 1, &st));
    };

    // === 测试 1：纯 GPU 硬解全片耗时 + 检查 DXGI 纹理直出率 ===
    int totalFrames = 0, dxgiFrames = 0;
    const double tDec0 = nowMs();
    for (;;) {
        DWORD si = 0, fl = 0;
        LONGLONG ts = 0;
        ComPtr<IMFSample> smp;
        hr = sr->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &si, &fl, &ts, smp.GetAddressOf());
        if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) break;
        if (!smp) continue;
        ++totalFrames;
        ComPtr<IMFMediaBuffer> buf;
        if (SUCCEEDED(smp->GetBufferByIndex(0, buf.GetAddressOf())) && buf) {
            ComPtr<IMFDXGIBuffer> db;
            ComPtr<ID3D11Texture2D> tex;
            UINT sub = 0;
            if (SUCCEEDED(buf.As(&db)) && db &&
                SUCCEEDED(db->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex.GetAddressOf()))) &&
                SUCCEEDED(db->GetSubresourceIndex(&sub))) {
                ++dxgiFrames;
            }
        }
    }
    const double tDecMs = nowMs() - tDec0;
    std::printf("GPU-PROBE [1-DECODE] frames=%d dxgi_tex=%d total=%.1fms per=%.2fms\n",
                totalFrames, dxgiFrames, tDecMs, totalFrames > 0 ? tDecMs / totalFrames : 0.0);

    // === 测试 2：色彩往返误差（Config 0/1/2）& 对比现版 MF RGB32 ===
    // 先用现版 MfVideoFrameReader::open 读第 0 帧和中间帧 BGRA 作为现版 RGB 基准
    std::vector<uint8_t> refRgb0;
    {
        MfVideoFrameReader legacy;
        if (legacy.open(path, true)) {
            const uint8_t* p = legacy.readFrameSequential(0, nullptr);
            if (p) refRgb0.assign(p, p + static_cast<size_t>(W) * H * 4);
            legacy.close();
        }
    }

    for (int mode = 0; mode < 3; ++mode) {
        // 重建 vpIn/vpOut 以免上次 SetColorSpace 残留
        vdev->CreateVideoProcessor(vpEnum.Get(), 0, vpIn.ReleaseAndGetAddressOf());
        vdev->CreateVideoProcessor(vpEnum.Get(), 0, vpOut.ReleaseAndGetAddressOf());
        setVpColors(mode);

        PROPVARIANT zpos{};
        zpos.vt = VT_I8;
        zpos.hVal.QuadPart = 0;
        sr->SetCurrentPosition(GUID_NULL, zpos);

        long long sumY = 0, sumUV = 0, pxY = 0, pxUV = 0, sumYDiffSigned = 0;
        int maxY = 0, maxUV = 0, sampled = 0;
        double rgbMad = -1.0, mB = 0.0, mG = 0.0, mR = 0.0;

        int fIdx = 0;
        for (;;) {
            DWORD si = 0, fl = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> smp;
            hr = sr->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &si, &fl, &ts, smp.GetAddressOf());
            if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) break;
            if (!smp) continue;
            const bool pick = (fIdx == 0 || fIdx == totalFrames / 4 || fIdx == totalFrames / 2 || fIdx == (totalFrames * 3) / 4 || fIdx == totalFrames - 1);
            ++fIdx;
            if (!pick) continue;

            ComPtr<IMFMediaBuffer> buf;
            ComPtr<IMFDXGIBuffer> db;
            ComPtr<ID3D11Texture2D> tex;
            UINT sub = 0;
            if (FAILED(smp->GetBufferByIndex(0, buf.GetAddressOf())) || !buf || FAILED(buf.As(&db)) ||
                FAILED(db->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex.GetAddressOf()))) ||
                FAILED(db->GetSubresourceIndex(&sub))) {
                continue;
            }
            std::vector<uint8_t> origNv12, rtNv12, gpuBgra;
            if (!readbackNv12(tex.Get(), sub, W, H, nv12Stg.Get(), origNv12)) continue;
            if (!runVpIn(tex.Get(), sub)) continue;
            if (sampled == 0 && !refRgb0.empty() && readbackBgra(bgraSrcTex.Get(), W, H, bgraStg.Get(), gpuBgra)) {
                long long sAbs = 0, sB = 0, sG = 0, sR = 0;
                const size_t nPx = static_cast<size_t>(W) * H;
                for (size_t i = 0; i < nPx; ++i) {
                    const int dB = static_cast<int>(gpuBgra[i * 4 + 0]) - static_cast<int>(refRgb0[i * 4 + 0]);
                    const int dG = static_cast<int>(gpuBgra[i * 4 + 1]) - static_cast<int>(refRgb0[i * 4 + 1]);
                    const int dR = static_cast<int>(gpuBgra[i * 4 + 2]) - static_cast<int>(refRgb0[i * 4 + 2]);
                    sAbs += std::abs(dB) + std::abs(dG) + std::abs(dR);
                    sB += dB; sG += dG; sR += dR;
                }
                rgbMad = static_cast<double>(sAbs) / static_cast<double>(nPx * 3);
                mB = static_cast<double>(sB) / static_cast<double>(nPx);
                mG = static_cast<double>(sG) / static_cast<double>(nPx);
                mR = static_cast<double>(sR) / static_cast<double>(nPx);
            }
            if (!runD2dPass() || !runVpOut(0)) continue;
            if (!readbackNv12(nv12OutPool[0].Get(), 0, W, H, nv12Stg.Get(), rtNv12)) continue;

            const size_t yN = static_cast<size_t>(W) * H;
            for (size_t i = 0; i < yN; ++i) {
                const int d = static_cast<int>(rtNv12[i]) - static_cast<int>(origNv12[i]);
                const int ad = d < 0 ? -d : d;
                sumY += ad; sumYDiffSigned += d;
                if (ad > maxY) maxY = ad;
            }
            for (size_t i = yN; i < yN + yN / 2; ++i) {
                const int d = std::abs(static_cast<int>(rtNv12[i]) - static_cast<int>(origNv12[i]));
                sumUV += d;
                if (d > maxUV) maxUV = d;
            }
            pxY += static_cast<long long>(yN);
            pxUV += static_cast<long long>(yN / 2);
            ++sampled;
        }
        const char* modeName = (mode == 0) ? "default" : (mode == 1 ? "bt601" : "bt709");
        std::printf("GPU-PROBE [2-COLOR %s] samples=%d Y_mad=%.3f(max=%d,meanD=%+.3f) UV_mad=%.3f(max=%d) | vs_legacy_RGB mad=%.3f(B%+.2f G%+.2f R%+.2f)\n",
                    modeName, sampled,
                    pxY ? static_cast<double>(sumY) / pxY : -1.0, maxY,
                    pxY ? static_cast<double>(sumYDiffSigned) / pxY : 0.0,
                    pxUV ? static_cast<double>(sumUV) / pxUV : -1.0, maxUV,
                    rgbMad, mB, mG, mR);
    }

    // 使用 bt601(mode 1) 测全片阶段 1 吞吐（GPU 解码 -> VP -> D2D -> VP -> 3.1MB NV12 回读）
    vdev->CreateVideoProcessor(vpEnum.Get(), 0, vpIn.ReleaseAndGetAddressOf());
    vdev->CreateVideoProcessor(vpEnum.Get(), 0, vpOut.ReleaseAndGetAddressOf());
    setVpColors(1);
    {
        PROPVARIANT zpos{};
        zpos.vt = VT_I8;
        zpos.hVal.QuadPart = 0;
        sr->SetCurrentPosition(GUID_NULL, zpos);
        std::vector<uint8_t> tmpNv12;
        int n = 0;
        const double t0 = nowMs();
        for (;;) {
            DWORD si = 0, fl = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> smp;
            hr = sr->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &si, &fl, &ts, smp.GetAddressOf());
            if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) break;
            if (!smp) continue;
            ComPtr<IMFMediaBuffer> buf;
            ComPtr<IMFDXGIBuffer> db;
            ComPtr<ID3D11Texture2D> tex;
            UINT sub = 0;
            if (FAILED(smp->GetBufferByIndex(0, buf.GetAddressOf())) || !buf || FAILED(buf.As(&db)) ||
                FAILED(db->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex.GetAddressOf()))) ||
                FAILED(db->GetSubresourceIndex(&sub))) {
                continue;
            }
            if (runVpIn(tex.Get(), sub) && runD2dPass() && runVpOut(0) &&
                readbackNv12(nv12OutPool[0].Get(), 0, W, H, nv12Stg.Get(), tmpNv12)) {
                ++n;
            }
        }
        const double ms = nowMs() - t0;
        std::printf("GPU-PROBE [3-STAGE1-READBACK] frames=%d total=%.1fms per=%.2fms\n",
                    n, ms, n > 0 ? ms / n : 0.0);
    }

    // === 测试 4：阶段 2 硬编 IMFSinkWriter 直收 MFCreateDXGISurfaceBuffer ===
    {
        wchar_t tmpDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmpDir);
        const std::wstring outMp4 = std::wstring(tmpDir) + L"yg_gpu_probe_out.mp4";
        DeleteFileW(outMp4.c_str());

        ComPtr<IMFAttributes> wattr;
        MFCreateAttributes(wattr.GetAddressOf(), 3);
        wattr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        wattr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        wattr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiMgr.Get());

        ComPtr<IMFSinkWriter> sw;
        DWORD vs = static_cast<DWORD>(-1);
        bool openOk = SUCCEEDED(MFCreateSinkWriterFromURL(outMp4.c_str(), nullptr, wattr.Get(), sw.GetAddressOf())) && sw;
        if (openOk) {
            ComPtr<IMFMediaType> ov, iv;
            MFCreateMediaType(ov.GetAddressOf());
            ov->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            ov->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
            ov->SetUINT32(MF_MT_AVG_BITRATE, 10000000);
            ov->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            MFSetAttributeSize(ov.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(W), static_cast<UINT32>(H));
            MFSetAttributeRatio(ov.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
            MFSetAttributeRatio(ov.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

            MFCreateMediaType(iv.GetAddressOf());
            iv->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            iv->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
            iv->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            iv->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(W));
            MFSetAttributeSize(iv.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(W), static_cast<UINT32>(H));
            MFSetAttributeRatio(iv.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
            MFSetAttributeRatio(iv.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

            openOk = SUCCEEDED(sw->AddStream(ov.Get(), &vs)) &&
                     SUCCEEDED(sw->SetInputMediaType(vs, iv.Get(), nullptr)) &&
                     SUCCEEDED(sw->BeginWriting());
        }
        bool isHwEnc = false;
        if (openOk) {
            ComPtr<IMFSinkWriterEx> ex;
            if (SUCCEEDED(sw.As(&ex)) && ex) {
                for (DWORD idx = 0;; ++idx) {
                    GUID cat{};
                    ComPtr<IMFTransform> tr;
                    if (FAILED(ex->GetTransformForStream(vs, idx, &cat, tr.GetAddressOf()))) break;
                    if (cat != MFT_CATEGORY_VIDEO_ENCODER) continue;
                    ComPtr<IMFAttributes> a;
                    UINT32 len = 0;
                    if (SUCCEEDED(tr->GetAttributes(a.GetAddressOf())) && a &&
                        SUCCEEDED(a->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &len))) {
                        isHwEnc = true;
                    }
                    break;
                }
            }
        }

        int wrote = 0;
        HRESULT failHr = S_OK;
        const double tEnc0 = nowMs();
        if (openOk) {
            PROPVARIANT zpos{};
            zpos.vt = VT_I8;
            zpos.hVal.QuadPart = 0;
            sr->SetCurrentPosition(GUID_NULL, zpos);
            const LONGLONG fDur = 10000000LL / fps;
            for (;;) {
                DWORD si = 0, fl = 0;
                LONGLONG ts = 0;
                ComPtr<IMFSample> smp;
                hr = sr->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &si, &fl, &ts, smp.GetAddressOf());
                if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) break;
                if (!smp) continue;
                ComPtr<IMFMediaBuffer> buf;
                ComPtr<IMFDXGIBuffer> db;
                ComPtr<ID3D11Texture2D> tex;
                UINT sub = 0;
                if (FAILED(smp->GetBufferByIndex(0, buf.GetAddressOf())) || !buf || FAILED(buf.As(&db)) ||
                    FAILED(db->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex.GetAddressOf()))) ||
                    FAILED(db->GetSubresourceIndex(&sub))) {
                    continue;
                }
                const int slot = wrote % 3;
                if (!runVpIn(tex.Get(), sub) || !runD2dPass() || !runVpOut(slot)) { failHr = E_FAIL; break; }
                ComPtr<IMFMediaBuffer> dxBuf;
                hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12OutPool[slot].Get(), 0, FALSE, dxBuf.GetAddressOf());
                if (FAILED(hr) || !dxBuf) { failHr = hr; break; }
                ComPtr<IMF2DBuffer> b2d;
                if (SUCCEEDED(dxBuf.As(&b2d)) && b2d) {
                    DWORD clen = 0;
                    if (SUCCEEDED(b2d->GetContiguousLength(&clen))) dxBuf->SetCurrentLength(clen);
                }
                ComPtr<IMFSample> outSmp;
                MFCreateSample(outSmp.GetAddressOf());
                outSmp->AddBuffer(dxBuf.Get());
                outSmp->SetSampleTime(static_cast<LONGLONG>(wrote) * fDur);
                outSmp->SetSampleDuration(fDur);
                hr = sw->WriteSample(vs, outSmp.Get());
                if (FAILED(hr)) { failHr = hr; break; }
                ++wrote;
            }
        }
        const double tWriteMs = nowMs() - tEnc0;
        const double tFin0 = nowMs();
        int finStatus = -1; // 0=ok, 1=fail, 2=stalled
        if (openOk && SUCCEEDED(failHr)) {
            auto prom = std::make_shared<std::promise<HRESULT>>();
            auto fut = prom->get_future();
            ComPtr<IMFSinkWriter> wCopy = sw;
            std::thread wt([wCopy, prom]() {
                HRESULT c = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                prom->set_value(wCopy->Finalize());
                if (SUCCEEDED(c)) CoUninitialize();
            });
            if (fut.wait_for(std::chrono::milliseconds(5000)) == std::future_status::ready) {
                wt.join();
                finStatus = SUCCEEDED(fut.get()) ? 0 : 1;
            } else {
                wt.detach();
                finStatus = 2;
            }
        }
        const double tFinMs = nowMs() - tFin0;
        const double tTotalMs = nowMs() - tEnc0;
        sw.Reset();

        WIN32_FILE_ATTRIBUTE_DATA fad{};
        const unsigned long outSize = GetFileAttributesExW(outMp4.c_str(), GetFileExInfoStandard, &fad) ? fad.nFileSizeLow : 0UL;
        std::printf("GPU-PROBE [4-STAGE2-DXGI-ENC] open=%d hw_enc=%d wrote=%d failHr=0x%08lx fin=%d(%.1fms) write=%.1fms total=%.1fms per=%.2fms bytes=%lu\n",
                    openOk ? 1 : 0, isHwEnc ? 1 : 0, wrote, static_cast<unsigned long>(failHr),
                    finStatus, tFinMs, tWriteMs, tTotalMs, wrote > 0 ? tTotalMs / wrote : 0.0, outSize);

        if (finStatus == 0 && outSize > 0) {
            // 与源片做 NV12 像素差验证
            const std::wstring diffArg = L"--clip-diff=\"" + outMp4 + L"\" \"" + path + L"\"";
            runClipDiffCli(diffArg);
        }
        DeleteFileW(outMp4.c_str());
    }

    sr.Reset();
    MFShutdown();
    if (SUCCEEDED(coHr)) CoUninitialize();
    return 0;
}

} // namespace yg
