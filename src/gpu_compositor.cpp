#include "gpu_compositor.h"

#include <d2d1_1.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cmath>
#include <cstring>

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
        // 圆形或圆角方形：等宽高
        cw = ch = std::clamp(minSide * ratio * 1.15f, 44.0f, minSide * 0.45f);
    } else {
        // 矩形圆角：保持摄像头真实宽高比（默认 4:3 或 16:9）
        float asp = std::clamp(camAspect, 1.0f, 1.9f);
        cw = std::clamp(fw * ratio, 64.0f, fw * 0.42f);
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
    if (!rt) return;
    const float fw = dstRect.right - dstRect.left;
    const float fh = dstRect.bottom - dstRect.top;
    if (fw < 8.0f || fh < 8.0f) return;

    ComPtr<ID2D1SolidColorBrush> br;
    if (FAILED(rt->CreateSolidColorBrush(colorFromRGB(0xFFFFFF), br.GetAddressOf())) || !br) return;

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
                rt->FillEllipse(D2D1::Ellipse(center, rOuter * 0.72f, rOuter * 0.72f), br.Get());
                br->SetColor(colorFromRGB(rgb, alpha * 0.92f));
                rt->DrawEllipse(D2D1::Ellipse(center, rOuter, rOuter), br.Get(), strokeW);

                if (s.eventType == CursorEventType::DoubleClick) {
                    float rInner = (6.0f + ease * 19.0f) * uiScale;
                    br->SetColor(colorFromRGB(0xFFFFFF, alpha * 0.85f));
                    rt->DrawEllipse(D2D1::Ellipse(center, rInner, rInner), br.Get(), strokeW * 0.75f);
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
            ComPtr<IDWriteTextFormat> fmt;
            if (SUCCEEDED(dwFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                      fontSize, L"zh-CN", fmt.GetAddressOf())) && fmt) {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ComPtr<IDWriteTextLayout> tl;
                float capW = 120.0f * uiScale;
                float capH = fontSize * 1.95f;
                if (SUCCEEDED(dwFactory->CreateTextLayout(active->text.c_str(), static_cast<UINT32>(active->text.size()),
                                                          fmt.Get(), fw * 0.78f, capH, tl.GetAddressOf())) && tl) {
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(tl->GetMetrics(&tm))) {
                        capW = std::clamp(tm.widthIncludingTrailingWhitespace + 30.0f * uiScale, 68.0f * uiScale, fw * 0.80f);
                    }
                }
                float bx0 = (dstRect.left + dstRect.right - capW) * 0.5f;
                float by1 = dstRect.bottom - std::max(14.0f, fh * 0.055f);
                D2D1_RECT_F box = D2D1::RectF(bx0, by1 - capH, bx0 + capW, by1);
                float rad = 9.0f * uiScale;
                br->SetColor(colorFromRGB(0x14161D, 0.88f * alpha));
                rt->FillRoundedRectangle(D2D1::RoundedRect(box, rad, rad), br.Get());
                br->SetColor(colorFromRGB(0x38BDF8, 0.72f * alpha));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(box, rad, rad), br.Get(), 1.5f * uiScale);
                br->SetColor(colorFromRGB(0xF8FAFC, alpha));
                rt->DrawTextW(active->text.c_str(), static_cast<UINT32>(active->text.size()), fmt.Get(), box, br.Get());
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
                                          cw * 0.5f + 1.5f * uiScale, ch * 0.5f + 1.5f * uiScale), br.Get());
        } else {
            rt->FillRoundedRectangle(D2D1::RoundedRect(shRc, rad, rad), br.Get());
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

        ComPtr<ID2D1Geometry> clipGeo;
        if (proj.camOverlay.style == 1) {
            ComPtr<ID2D1EllipseGeometry> eg;
            d2dFactory->CreateEllipseGeometry(
                D2D1::Ellipse(D2D1::Point2F((cr.left + cr.right) * 0.5f, (cr.top + cr.bottom) * 0.5f), cw * 0.5f, ch * 0.5f),
                eg.GetAddressOf());
            clipGeo = eg;
        } else {
            ComPtr<ID2D1RoundedRectangleGeometry> rg;
            d2dFactory->CreateRoundedRectangleGeometry(D2D1::RoundedRect(cr, rad, rad), rg.GetAddressOf());
            clipGeo = rg;
        }

        if (clipGeo) {
            ComPtr<ID2D1Layer> layer;
            if (SUCCEEDED(rt->CreateLayer(nullptr, layer.GetAddressOf())) && layer) {
                rt->PushLayer(D2D1::LayerParameters(cr, clipGeo.Get()), layer.Get());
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
                            br.Get(), 2.0f * uiScale);
        } else {
            rt->DrawRoundedRectangle(D2D1::RoundedRect(cr, rad, rad), br.Get(), 2.0f * uiScale);
        }
    }
}

// ==================== GpuFrameCompositor ====================

GpuFrameCompositor::GpuFrameCompositor() = default;
GpuFrameCompositor::~GpuFrameCompositor() { release(); }

bool GpuFrameCompositor::init(int outW, int outH) {
    release();
    if (outW < 32 || outH < 32) return false;

    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };
    HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        fls, ARRAYSIZE(fls), D3D11_SDK_VERSION,
        d3dDev_.ReleaseAndGetAddressOf(), nullptr, d3dCtx_.ReleaseAndGetAddressOf());
    if (FAILED(hr) || !d3dDev_) return false;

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
    return true;
}

void GpuFrameCompositor::release() {
    ready_ = false;
    outW_ = outH_ = 0;
    srcBmpW_ = srcBmpH_ = 0;
    camBmpW_ = camBmpH_ = 0;
    lastSrcId_ = 0;
    lastCamId_ = 0;
    if (dc_) dc_->SetTarget(nullptr);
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
    drawEditorOverlaysD2D(dc_.Get(), d2dFactory_.Get(), dwFactory_.Get(),
                          proj, cam, srcMs, dstRect,
                          activeCamBmp, static_cast<float>(camBmpW_), static_cast<float>(camBmpH_));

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

} // namespace yg
