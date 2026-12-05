#include "overlay.h"
#include "lang.h"
#include "overlay_pack.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include "translate_worker.h"
#include "qr_scanner.h"
#include <imm.h>
#include <thread>

namespace yg {

namespace {

constexpr UINT WM_OCR_DONE       = WM_APP + 201;
constexpr UINT WM_TRANSLATE_DONE = WM_APP + 202;

struct TranslatePanelPayload {
    bool ok = false;
    std::wstring error;
    std::wstring direction;
    std::wstring ocrText;
    std::wstring translatedText;
    std::wstring bilingualText;
    size_t lineCount = 0;
    double totalMs = 0.0;
};
constexpr UINT_PTR kTimerCaret = 1;
constexpr wchar_t kOverlayClass[] = L"YGShot_OverlayWindow";
constexpr uint32_t kPalette[7] = {
    0xEF4444, // 红
    0xF59E0B, // 橙
    0x22C55E, // 绿
    0x3B82F6, // 蓝
    0xA855F7, // 紫
    0xFFFFFF, // 白
    0x111827, // 黑
};
constexpr float kMinStrokeW      = 1.0f;
constexpr float kMaxStrokeW      = 20.0f;
constexpr float kMinZoom         = 1.5f;
constexpr float kMaxZoom         = 4.0f;
constexpr float kMinFontSize     = 12.0f;
constexpr float kMaxFontSize     = 120.0f;
constexpr float kMinOutlineW     = 1.0f;
constexpr float kMaxOutlineW     = 12.0f;
constexpr uint32_t kOutlinePalette[7] = {
    0xFFFFFF, // 白
    0x111827, // 黑
    0xEF4444, // 红
    0xF59E0B, // 橙
    0x22C55E, // 绿
    0x3B82F6, // 蓝
    0xA855F7, // 紫
};

bool pointInRectF(POINT pt, const D2D1_RECT_F& r) {
    return pt.x >= r.left && pt.x <= r.right && pt.y >= r.top && pt.y <= r.bottom;
}

RECT getMonitorRectForPoint(POINT screenPt, const RECT& virtualBounds) {
    HMONITOR mon = MonitorFromPoint(screenPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    if (mon && GetMonitorInfoW(mon, &mi)) {
        RECT r = mi.rcMonitor;
        OffsetRect(&r, -virtualBounds.left, -virtualBounds.top);
        return r;
    }
    return RECT{ 0, 0, rectW(virtualBounds), rectH(virtualBounds) };
}

} // namespace

OverlayWindow::~OverlayWindow() {
    destroy();
}

bool OverlayWindow::start(HINSTANCE hInst, HWND ownerMsgHwnd, OverlayCallbacks cb) {
    if (open_) return true;
    hInst_ = hInst;
    ownerMsgHwnd_ = ownerMsgHwnd;
    cb_ = std::move(cb);

    if (!gfx().init()) {
        if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ErrInitD2D));
        return false;
    }
    if (!captureVirtualScreen(virtualBounds_, screenImg_)) {
        if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ErrCaptureScreen));
        return false;
    }
    windows_ = enumerateTopWindows(virtualBounds_);

    // 重置会话状态
    hasSelection_ = false;
    selRect_ = {};
    hasHoverWin_ = false;
    dragMode_ = DragMode::None;
    resizeHandle_ = -1;
    doc_.clear();
    activeTool_ = ToolType::None;
    hasDraft_ = false;
    selectedItem_ = -1;
    hoverItem_ = -1;
    movedAnnotation_ = false;
    hoverBtnIdx_ = -1;
    subSliderTrack_ = {};
    subSliderHit_ = {};
    subSliderIsFont_ = false;
    subSliderIsMask_ = false;
    subSliderIsZoom_ = false;
    outlineSliderTrack_ = {};
    outlineSliderHit_ = {};
    draggingSlider_ = ActiveSlider::None;
    hoverSlider_ = ActiveSlider::None;
    sliderUndoPushed_ = false;
    toastText_.clear();
    ocrBusy_ = false;
    ocrSeq_++;
    translateBusy_ = false;
    translateSeq_++;
    ocrPanelSyncPending_ = false;
    lastOcrText_.clear();
    lastTransText_.clear();
    textEditing_ = false;
    textBuf_.clear();
    imeCompStr_.clear();
    textCaret_ = 0;
    textAnchor_ = 0;
    textSelecting_ = false;
    textMovingBox_ = false;
    textResizingBox_ = false;
    editingTextIdx_ = -1;
    savedImc_ = nullptr;

    if (!hwnd_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst_;
        wc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
        wc.lpszClassName = kOverlayClass;
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kOverlayClass, L"YGShot Overlay",
            WS_POPUP,
            virtualBounds_.left, virtualBounds_.top,
            rectW(virtualBounds_), rectH(virtualBounds_),
            nullptr, nullptr, hInst_, this);
        if (!hwnd_) {
            if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ErrCreateOverlay));
            screenImg_.reset();
            windows_.clear();
            return false;
        }
        rtBounds_ = virtualBounds_;
    } else {
        // 复用已创建窗口；仅在虚拟桌面位置/尺寸变更时移动并通知 RenderTarget 调整大小
        const bool posOrSizeChanged =
            rtBounds_.left != virtualBounds_.left || rtBounds_.top != virtualBounds_.top ||
            rtBounds_.right != virtualBounds_.right || rtBounds_.bottom != virtualBounds_.bottom;
        if (posOrSizeChanged) {
            if (rectW(rtBounds_) != rectW(virtualBounds_) || rectH(rtBounds_) != rectH(virtualBounds_)) {
                discardRenderTarget();
            }
            SetWindowPos(hwnd_, HWND_TOPMOST,
                         virtualBounds_.left, virtualBounds_.top,
                         rectW(virtualBounds_), rectH(virtualBounds_),
                         SWP_NOACTIVATE);
            rtBounds_ = virtualBounds_;
        }
    }

    // 预上传新截图位图，确保窗口显示瞬间第一帧零黑闪
    screenBmp_.Reset();
    if (!ensureRenderTarget()) {
        if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ErrInitRenderTarget));
        screenImg_.reset();
        windows_.clear();
        return false;
    }

    // 非文字编辑态先断开 IME，避免按快捷键 C/Z 等弹出输入法候选框（参考 sniplite）
    savedImc_ = ImmAssociateContext(hwnd_, nullptr);
    open_ = true;

    POINT cursor{};
    GetCursorPos(&cursor);
    lastMousePt_ = POINT{ cursor.x - virtualBounds_.left, cursor.y - virtualBounds_.top };
    updateHoverWindow(lastMousePt_);

    SetWindowPos(hwnd_, HWND_TOPMOST,
                 virtualBounds_.left, virtualBounds_.top,
                 rectW(virtualBounds_), rectH(virtualBounds_),
                 SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
    UpdateWindow(hwnd_);
    return true;
}

void OverlayWindow::close() {
    if (!open_) return;
    open_ = false;
    closeOcrResultPanel();
    commitTextEdit(false);
    // 保留 hwnd_ 与轻量 ID2D1HwndRenderTarget 以实现下次秒开，仅释放大图位图与会话内存
    screenBmp_.Reset();
    if (hwnd_) {
        if (GetCapture() == hwnd_) ReleaseCapture();
        KillTimer(hwnd_, kTimerCaret);
        if (savedImc_) {
            ImmAssociateContext(hwnd_, savedImc_);
            savedImc_ = nullptr;
        }
        ShowWindow(hwnd_, SW_HIDE);
    }
    screenImg_.reset();
    windows_.clear();
    windows_.shrink_to_fit();
    doc_.clear();
    mainButtons_.clear();
    subButtons_.clear();
    outlineButtons_.clear();
    mainBarRect_ = {};
    subBarRect_ = {};
    outlineBarRect_ = {};
    subSliderTrack_ = {};
    subSliderHit_ = {};
    subSliderIsFont_ = false;
    subSliderIsMask_ = false;
    subSliderIsZoom_ = false;
    outlineSliderTrack_ = {};
    outlineSliderHit_ = {};
    draggingSlider_ = ActiveSlider::None;
    hoverSlider_ = ActiveSlider::None;
    sliderUndoPushed_ = false;
    ocrBusy_ = false;
    ocrSeq_++;
    translateBusy_ = false;
    translateSeq_++;
    ocrPanelSyncPending_ = false;
    lastOcrText_.clear();
    lastTransText_.clear();
    textEditing_ = false;
    textBuf_.clear();
    imeCompStr_.clear();
    textCaret_ = 0;
    textAnchor_ = 0;
    textSelecting_ = false;
    textMovingBox_ = false;
    textResizingBox_ = false;
    editingTextIdx_ = -1;
    savedImc_ = nullptr;
    if (cb_.onClosed) {
        auto fn = std::move(cb_.onClosed);
        cb_ = {};
        fn();
    }
}

void OverlayWindow::destroy() {
    if (open_) {
        cb_.onClosed = nullptr; // 退出销毁阶段不再触发回调
        close();
    }
    discardRenderTarget();
    if (hwnd_) {
        if (savedImc_) {
            ImmAssociateContext(hwnd_, savedImc_);
            savedImc_ = nullptr;
        }
        HWND h = hwnd_;
        hwnd_ = nullptr;
        DestroyWindow(h);
    }
    rtBounds_ = {};
}

bool OverlayWindow::ensureRenderTarget() {
    if (rt_ && screenBmp_) return true;
    if (!hwnd_ || screenImg_.empty() || !gfx().init()) return false;

    const D2D1_SIZE_U targetSize = D2D1::SizeU(static_cast<UINT32>(screenImg_.width),
                                               static_cast<UINT32>(screenImg_.height));
    if (rt_) {
        D2D1_SIZE_U curSize = rt_->GetPixelSize();
        if (curSize.width != targetSize.width || curSize.height != targetSize.height) {
            if (FAILED(rt_->Resize(targetSize))) {
                rt_.Reset();
            }
        }
    }
    if (!rt_) {
        D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            96.0f, 96.0f);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps = D2D1::HwndRenderTargetProperties(
            hwnd_, targetSize, D2D1_PRESENT_OPTIONS_IMMEDIATELY);

        if (FAILED(gfx().d2d->CreateHwndRenderTarget(rtProps, hwndProps, &rt_))) return false;
        rt_->SetDpi(96.0f, 96.0f); // 1:1 物理像素坐标，根治多屏混合 DPI 偏移
    }

    D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    if (FAILED(rt_->CreateBitmap(targetSize,
                                 screenImg_.pixels.data(), static_cast<UINT32>(screenImg_.stride()),
                                 bmpProps, &screenBmp_))) {
        rt_.Reset();
        return false;
    }
    return true;
}

void OverlayWindow::discardRenderTarget() {
    screenBmp_.Reset();
    rt_.Reset();
}

void OverlayWindow::updateHoverWindow(POINT pt) {
    hasHoverWin_ = false;
    for (const auto& w : windows_) {
        if (PtInRect(&w.rect, pt)) {
            hoverWinRect_ = w.rect;
            hasHoverWin_ = true;
            return;
        }
    }
    // 兜底：当前鼠标所在显示器全屏
    POINT screenPt{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top };
    hoverWinRect_ = getMonitorRectForPoint(screenPt, virtualBounds_);
    hasHoverWin_ = true;
}

void OverlayWindow::clampSelection() {
    selRect_.left   = std::clamp<int>(selRect_.left, 0, screenImg_.width);
    selRect_.top    = std::clamp<int>(selRect_.top, 0, screenImg_.height);
    selRect_.right  = std::clamp<int>(selRect_.right, selRect_.left, screenImg_.width);
    selRect_.bottom = std::clamp<int>(selRect_.bottom, selRect_.top, screenImg_.height);
}

int OverlayWindow::hitTestResizeHandle(POINT pt, float dpi) const {
    if (!hasSelection_) return -1;
    const float r = 7.0f * dpi;
    const float mx = (selRect_.left + selRect_.right) * 0.5f;
    const float my = (selRect_.top + selRect_.bottom) * 0.5f;
    const D2D1_POINT_2F handles[8] = {
        { (float)selRect_.left,  (float)selRect_.top },
        { mx,                    (float)selRect_.top },
        { (float)selRect_.right, (float)selRect_.top },
        { (float)selRect_.right, my },
        { (float)selRect_.right, (float)selRect_.bottom },
        { mx,                    (float)selRect_.bottom },
        { (float)selRect_.left,  (float)selRect_.bottom },
        { (float)selRect_.left,  my },
    };
    for (int i = 0; i < 8; ++i) {
        if (std::abs(pt.x - handles[i].x) <= r && std::abs(pt.y - handles[i].y) <= r) return i;
    }
    return -1;
}

void OverlayWindow::layoutToolbars(float dpi) {
    mainButtons_.clear();
    subButtons_.clear();
    outlineButtons_.clear();
    mainBarRect_ = {};
    subBarRect_ = {};
    outlineBarRect_ = {};
    subSliderTrack_ = {};
    subSliderHit_ = {};
    subSliderIsFont_ = false;
    subSliderIsMask_ = false;
    subSliderIsZoom_ = false;
    outlineSliderTrack_ = {};
    outlineSliderHit_ = {};
    if (!hasSelection_ || rectW(selRect_) < 4 || rectH(selRect_) < 4) return;

    struct Spec { ActionId id; const wchar_t* tip; bool gapAfter; };
    const Spec specs[] = {
        { ActionId::GroupShape,      tr(StrId::ToolGroupShape),    false },
        { ActionId::GroupBrush,      tr(StrId::ToolGroupBrush),    false },
        { ActionId::GroupMask,       tr(StrId::ToolGroupMask),     false },
        { ActionId::ToolMagnifier,   tr(StrId::ToolMagnifier),     false },
        { ActionId::ToolStep,        tr(StrId::ToolStep),          false },
        { ActionId::ToolText,        tr(StrId::ToolText),          true  },
        { ActionId::Undo,            tr(StrId::ToolUndo),          false },
        { ActionId::Redo,            tr(StrId::ToolRedo),          true  },
        { ActionId::Ocr,             tr(StrId::ToolOcr),           false },
        { ActionId::Translate,       tr(StrId::ToolTranslate),     false },
        { ActionId::QrScan,          tr(StrId::ToolQrScan),        false },
        { ActionId::ScrollCapture,   tr(StrId::ToolScrollCapture), false },
        { ActionId::Pin,             tr(StrId::ToolPin),           false },
        { ActionId::Save,            tr(StrId::ToolSave),          false },
        { ActionId::Cancel,          tr(StrId::ToolExit),          false },
        { ActionId::CopyOk,          tr(StrId::ToolCopyDone),      false },
    };

    const float btnW = 32.0f * dpi;
    const float btnH = 30.0f * dpi;
    const float padX = 8.0f * dpi;
    const float padY = 5.0f * dpi;
    const float gap  = 3.0f * dpi;
    const float sep  = 10.0f * dpi;

    float totalW = padX * 2;
    for (size_t i = 0; i < ARRAYSIZE(specs); ++i) {
        totalW += btnW;
        if (i + 1 < ARRAYSIZE(specs)) totalW += specs[i].gapAfter ? sep : gap;
    }
    const float barH = btnH + padY * 2;
    const bool hasSel = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()));
    const ToolType selType = hasSel ? doc_.items()[selectedItem_].type : ToolType::None;
    const bool selectedIsText = hasSel && selType == ToolType::Text;
    const bool showTextStyle = (activeTool_ == ToolType::Text || textEditing_ || selectedIsText);
    const bool curOutlineOn = textEditing_ ? textOutline_
                                           : (selectedIsText ? doc_.items()[selectedItem_].outline : activeOutline_);
    const bool showSub = (activeTool_ != ToolType::None || showTextStyle || hasSel);
    const bool showOutlineBar = showTextStyle && curOutlineOn;
    const float subH = 34.0f * dpi;
    const float rowGap = 6.0f * dpi;
    const float margin = 8.0f * dpi;

    POINT anchorScreen{ selRect_.right + virtualBounds_.left, selRect_.bottom + virtualBounds_.top };
    RECT mon = getMonitorRectForPoint(anchorScreen, virtualBounds_);

    float bx = static_cast<float>(selRect_.right) - totalW;
    bx = std::clamp(bx, static_cast<float>(mon.left) + margin,
                    std::max(static_cast<float>(mon.left) + margin, static_cast<float>(mon.right) - totalW - margin));

    float extraH = 0.0f;
    if (showSub) extraH += rowGap + subH;
    if (showOutlineBar) extraH += rowGap + subH;
    float needH = barH + extraH;

    float by = static_cast<float>(selRect_.bottom) + margin;
    bool subAbove = false;
    if (by + needH > mon.bottom - margin) {
        float aboveY = static_cast<float>(selRect_.top) - margin - barH;
        if (aboveY - extraH >= mon.top + margin) {
            by = aboveY;
            subAbove = true;
        } else {
            by = static_cast<float>(selRect_.bottom) - margin - barH;
            subAbove = true;
        }
    }

    mainBarRect_ = D2D1::RectF(bx, by, bx + totalW, by + barH);
    float cx = bx + padX;
    for (size_t i = 0; i < ARRAYSIZE(specs); ++i) {
        mainButtons_.push_back(BarButton{
            specs[i].id,
            D2D1::RectF(cx, by + padY, cx + btnW, by + padY + btnH),
            specs[i].tip, 0
        });
        cx += btnW + (specs[i].gapAfter ? sep : gap);
    }

    const float subPadX = 10.0f * dpi;
    const float itemS = 24.0f * dpi;
    const float itemGap = 4.0f * dpi;
    const float groupGap = 10.0f * dpi;

    // 严格按实际子项累加宽度，所有工具的粗细/字号统一使用 SnowAir 风格水平拖动条 + 数值
    if (showSub) {
        const ToolType effTool = showTextStyle ? ToolType::Text
                                               : (hasSel && activeTool_ == ToolType::None ? selType : activeTool_);
        const bool inShapeGroup = (effTool == ToolType::Rect || effTool == ToolType::Ellipse ||
                                   effTool == ToolType::Line || effTool == ToolType::Arrow);
        const bool inBrushGroup = (effTool == ToolType::Pen || effTool == ToolType::Highlighter);
        const bool inMaskGroup  = (effTool == ToolType::Mosaic || effTool == ToolType::Blur);
        const bool needColor = !inMaskGroup;
        subSliderIsFont_ = showTextStyle;
        subSliderIsMask_ = inMaskGroup;
        subSliderIsZoom_ = (effTool == ToolType::Magnifier);

        std::vector<BarButton> tmp;
        float x = subPadX;
        if (inShapeGroup) {
            tmp.push_back(BarButton{ ActionId::ToolRect,    D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolRect), 0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolEllipse, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolEllipse), 0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolLine,    D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolLine), 0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolArrow,   D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolArrow), 0 }); x += itemS;
        } else if (inBrushGroup) {
            tmp.push_back(BarButton{ ActionId::ToolPen,         D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolPen),         0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolHighlighter, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolHighlighter), 0 }); x += itemS;
        } else if (inMaskGroup) {
            tmp.push_back(BarButton{ ActionId::ToolMosaic, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolMosaic),    0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolBlur,   D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolBlur),      0 }); x += itemS + groupGap * 0.7f;
            tmp.push_back(BarButton{ ActionId::MaskBrush,  D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolMaskBrush), 0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::MaskRect,   D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolMaskRect),  0 }); x += itemS;
        } else if (showTextStyle) {
            const float fontBtnW = 88.0f * dpi;
            tmp.push_back(BarButton{ ActionId::TextFont,    D2D1::RectF(x, 0, x + fontBtnW, itemS), tr(StrId::ToolSelectFont),    0 }); x += fontBtnW + itemGap + 2.0f * dpi;
            tmp.push_back(BarButton{ ActionId::TextBold,    D2D1::RectF(x, 0, x + itemS, itemS),    tr(StrId::ToolBold),          0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::TextItalic,  D2D1::RectF(x, 0, x + itemS, itemS),    tr(StrId::ToolItalic),        0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::TextOutline, D2D1::RectF(x, 0, x + itemS, itemS),    tr(StrId::ToolOutlineToggle), 0 }); x += itemS;
        }
        if (needColor) {
            if (!tmp.empty()) x += groupGap;
            const ActionId colorIds[7] = {
                ActionId::Color0, ActionId::Color1, ActionId::Color2, ActionId::Color3,
                ActionId::Color4, ActionId::Color5, ActionId::Color6
            };
            const StrId colorTipIds[7] = {
                StrId::ColRed, StrId::ColOrange, StrId::ColGreen, StrId::ColBlue,
                StrId::ColPurple, StrId::ColWhite, StrId::ColBlack
            };
            for (int i = 0; i < 7; ++i) {
                tmp.push_back(BarButton{ colorIds[i], D2D1::RectF(x, 0, x + itemS, itemS), tr(colorTipIds[i]), kPalette[i] });
                x += itemS + itemGap;
            }
            tmp.push_back(BarButton{ ActionId::CustomColor, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolCustomColor), 0 });
            x += itemS;
        }

        // 右侧统一接粗细/字号水平拖动条 + 数值读数
        if (!tmp.empty()) x += groupGap + 4.0f * dpi;
        else x += 6.0f * dpi;
        const float sliderRelL = x;
        const float sliderW = 112.0f * dpi;
        const float sliderRelR = sliderRelL + sliderW;
        x = sliderRelR + 8.0f * dpi + 30.0f * dpi;

        const float sw = x + subPadX;
        float sx = std::clamp(bx, static_cast<float>(mon.left) + margin,
                              std::max(static_cast<float>(mon.left) + margin, static_cast<float>(mon.right) - sw - margin));
        float sy = subAbove ? (by - rowGap - subH) : (by + barH + rowGap);
        subBarRect_ = D2D1::RectF(sx, sy, sx + sw, sy + subH);
        const float iy = sy + (subH - itemS) * 0.5f;
        for (auto& b : tmp) {
            b.rect.left += sx; b.rect.right += sx;
            b.rect.top  = iy;  b.rect.bottom = iy + itemS;
            subButtons_.push_back(b);
        }
        const float midY = sy + subH * 0.5f;
        const float trackHalfH = 2.2f * dpi;
        subSliderTrack_ = D2D1::RectF(sx + sliderRelL, midY - trackHalfH, sx + sliderRelR, midY + trackHalfH);
        subSliderHit_   = D2D1::RectF(sx + sliderRelL - 8.0f * dpi, sy, sx + sliderRelR + 8.0f * dpi, sy + subH);
    }

    // 开启文字描边时自动展开专属「描边颜色 + 自选描边色 + 描边粗细拖动条」条
    if (showOutlineBar) {
        std::vector<BarButton> tmp;
        float x = subPadX + 34.0f * dpi; // 左侧留给 “描边” 标签
        const ActionId oColIds[7] = {
            ActionId::OutlineColor0, ActionId::OutlineColor1, ActionId::OutlineColor2, ActionId::OutlineColor3,
            ActionId::OutlineColor4, ActionId::OutlineColor5, ActionId::OutlineColor6
        };
        const StrId oColTipIds[7] = {
            StrId::OColWhite, StrId::OColBlack, StrId::OColRed, StrId::OColOrange,
            StrId::OColGreen, StrId::OColBlue, StrId::OColPurple
        };
        for (int i = 0; i < 7; ++i) {
            tmp.push_back(BarButton{ oColIds[i], D2D1::RectF(x, 0, x + itemS, itemS), tr(oColTipIds[i]), kOutlinePalette[i] });
            x += itemS + itemGap;
        }
        tmp.push_back(BarButton{ ActionId::OutlineCustomColor, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolOutlineCustomColor), 0 });
        x += itemS;

        // 描边粗细水平拖动条 + 右侧像素值读数（1~12）
        x += groupGap + 4.0f * dpi;
        const float sliderRelL = x;
        const float sliderW = 112.0f * dpi;
        const float sliderRelR = sliderRelL + sliderW;
        x = sliderRelR + 8.0f * dpi + 24.0f * dpi; // 右侧数值显示区

        const float ow = x + subPadX;
        float ox = std::clamp(subBarRect_.left, static_cast<float>(mon.left) + margin,
                              std::max(static_cast<float>(mon.left) + margin, static_cast<float>(mon.right) - ow - margin));
        float oy = subAbove ? (subBarRect_.top - rowGap - subH) : (subBarRect_.bottom + rowGap);
        outlineBarRect_ = D2D1::RectF(ox, oy, ox + ow, oy + subH);
        const float iy = oy + (subH - itemS) * 0.5f;
        for (auto& b : tmp) {
            b.rect.left += ox; b.rect.right += ox;
            b.rect.top  = iy;  b.rect.bottom = iy + itemS;
            outlineButtons_.push_back(b);
        }
        const float midY = oy + subH * 0.5f;
        const float trackHalfH = 2.2f * dpi;
        outlineSliderTrack_ = D2D1::RectF(ox + sliderRelL, midY - trackHalfH, ox + sliderRelR, midY + trackHalfH);
        outlineSliderHit_   = D2D1::RectF(ox + sliderRelL - 8.0f * dpi, oy, ox + sliderRelR + 8.0f * dpi, oy + subH);
    }
}

const OverlayWindow::BarButton* OverlayWindow::hitTestToolbar(POINT pt) const {
    for (const auto& b : mainButtons_) {
        if (pointInRectF(pt, b.rect)) return &b;
    }
    for (const auto& b : subButtons_) {
        if (pointInRectF(pt, b.rect)) return &b;
    }
    for (const auto& b : outlineButtons_) {
        if (pointInRectF(pt, b.rect)) return &b;
    }
    return nullptr;
}

void OverlayWindow::drawToolIcon(ActionId id, const D2D1_RECT_F& rc, D2D1_COLOR_F color, float dpi) {
    // 分组按钮动态显示当前记住的子工具图标
    if (id == ActionId::GroupShape) {
        id = (lastShapeTool_ == ToolType::Ellipse) ? ActionId::ToolEllipse
           : (lastShapeTool_ == ToolType::Line)    ? ActionId::ToolLine
           : (lastShapeTool_ == ToolType::Arrow)   ? ActionId::ToolArrow
                                                   : ActionId::ToolRect;
    } else if (id == ActionId::GroupBrush) {
        id = (lastBrushTool_ == ToolType::Highlighter) ? ActionId::ToolHighlighter : ActionId::ToolPen;
    } else if (id == ActionId::GroupMask) {
        id = (lastMaskTool_ == ToolType::Blur) ? ActionId::ToolBlur : ActionId::ToolMosaic;
    }

    ComPtr<ID2D1SolidColorBrush> br;
    rt_->CreateSolidColorBrush(color, &br);
    const float cx = (rc.left + rc.right) * 0.5f;
    const float cy = (rc.top + rc.bottom) * 0.5f;
    const float minDim = std::min(rc.right - rc.left, rc.bottom - rc.top);
    const float s = std::min(7.0f * dpi, minDim * 0.26f);
    const float sw = (s < 6.4f * dpi) ? (1.6f * dpi) : (1.8f * dpi);

    switch (id) {
    case ActionId::ToolRect:
        rt_->DrawRectangle(D2D1::RectF(cx - s, cy - s * 0.78f, cx + s, cy + s * 0.78f), br.Get(), sw);
        break;
    case ActionId::ToolEllipse:
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s, s * 0.78f), br.Get(), sw);
        break;
    case ActionId::ToolLine:
        rt_->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.7f), D2D1::Point2F(cx + s, cy - s * 0.7f), br.Get(), sw);
        break;
    case ActionId::ToolArrow:
        rt_->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.7f), D2D1::Point2F(cx + s, cy - s * 0.7f), br.Get(), sw);
        rt_->DrawLine(D2D1::Point2F(cx + s, cy - s * 0.7f), D2D1::Point2F(cx + s * 0.1f, cy - s * 0.7f), br.Get(), sw);
        rt_->DrawLine(D2D1::Point2F(cx + s, cy - s * 0.7f), D2D1::Point2F(cx + s, cy + s * 0.2f), br.Get(), sw);
        break;
    case ActionId::ToolPen:
        rt_->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.6f), D2D1::Point2F(cx - s * 0.2f, cy - s * 0.6f), br.Get(), sw);
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.2f, cy - s * 0.6f), D2D1::Point2F(cx + s * 0.3f, cy + s * 0.4f), br.Get(), sw);
        rt_->DrawLine(D2D1::Point2F(cx + s * 0.3f, cy + s * 0.4f), D2D1::Point2F(cx + s, cy - s * 0.5f), br.Get(), sw);
        break;
    case ActionId::ToolHighlighter:
        rt_->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.3f), D2D1::Point2F(cx + s, cy - s * 0.3f), br.Get(), 4.5f * dpi);
        break;
    case ActionId::ToolMosaic: {
        float c = s * 0.66f;
        for (int r = 0; r < 3; ++r)
            for (int k = 0; k < 3; ++k)
                if ((r + k) % 2 == 0)
                    rt_->FillRectangle(D2D1::RectF(cx - s + k * c, cy - s + r * c,
                                                   cx - s + (k + 1) * c, cy - s + (r + 1) * c), br.Get());
        break;
    }
    case ActionId::ToolBlur:
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.9f, s * 0.9f), br.Get(), sw * 0.8f);
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.45f, s * 0.45f), br.Get());
        break;
    case ActionId::MaskBrush:
        // 圆形笔刷涂抹图标
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.85f, cy + s * 0.45f), D2D1::Point2F(cx - s * 0.15f, cy - s * 0.45f), br.Get(), sw * 1.15f);
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.15f, cy - s * 0.45f), D2D1::Point2F(cx + s * 0.45f, cy + s * 0.35f), br.Get(), sw * 1.15f);
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + s * 0.72f, cy - s * 0.25f), s * 0.34f, s * 0.34f), br.Get());
        break;
    case ActionId::MaskRect: {
        // 矩形框选打码图标（虚线矩形 + 内部小方块）
        ComPtr<ID2D1StrokeStyle> ds;
        D2D1_STROKE_STYLE_PROPERTIES dsp = D2D1::StrokeStyleProperties();
        dsp.dashStyle = D2D1_DASH_STYLE_DASH;
        gfx().d2d->CreateStrokeStyle(dsp, nullptr, 0, &ds);
        rt_->DrawRectangle(D2D1::RectF(cx - s * 0.95f, cy - s * 0.78f, cx + s * 0.95f, cy + s * 0.78f), br.Get(), sw * 0.9f, ds.Get());
        rt_->FillRectangle(D2D1::RectF(cx - s * 0.42f, cy - s * 0.32f, cx + s * 0.42f, cy + s * 0.32f), br.Get());
        break;
    }
    case ActionId::ToolMagnifier: {
        float lx = cx - s * 0.18f;
        float ly = cy - s * 0.18f;
        float lr = s * 0.68f;
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(lx, ly), lr, lr), br.Get(), sw);
        rt_->DrawLine(D2D1::Point2F(lx + lr * 0.72f, ly + lr * 0.72f),
                      D2D1::Point2F(cx + s * 0.95f, cy + s * 0.95f), br.Get(), sw * 1.15f);
        float p = lr * 0.44f;
        rt_->DrawLine(D2D1::Point2F(lx - p, ly), D2D1::Point2F(lx + p, ly), br.Get(), sw * 0.8f);
        rt_->DrawLine(D2D1::Point2F(lx, ly - p), D2D1::Point2F(lx, ly + p), br.Get(), sw * 0.8f);
        break;
    }
    case ActionId::ToolStep:
    case ActionId::ToolText:
    case ActionId::Undo:
    case ActionId::Redo:
    case ActionId::Ocr:
    case ActionId::Translate:
    case ActionId::QrScan:
    case ActionId::ScrollCapture:
    case ActionId::Pin:
    case ActionId::Save:
    case ActionId::Cancel:
    case ActionId::CopyOk: {
        const wchar_t* glyph = L"";
        switch (id) {
        case ActionId::ToolStep:      glyph = L"①"; break;
        case ActionId::ToolText:      glyph = L"T"; break;
        case ActionId::Undo:          glyph = L"↶"; break;
        case ActionId::Redo:          glyph = L"↷"; break;
        case ActionId::Ocr:           glyph = tr(StrId::GlyphOcr); break;
        case ActionId::Translate:     glyph = tr(StrId::GlyphTranslate); break;
        case ActionId::QrScan:        glyph = tr(StrId::GlyphQr); break;
        case ActionId::ScrollCapture: glyph = tr(StrId::GlyphScroll); break;
        case ActionId::Pin:           glyph = tr(StrId::GlyphPin); break;
        case ActionId::Save:          glyph = tr(StrId::GlyphSave); break;
        case ActionId::Cancel:        glyph = L"✕"; break;
        case ActionId::CopyOk:        glyph = L"✓"; break;
        default: break;
        }
        ComPtr<IDWriteTextFormat> fmt;
        size_t glen = wcslen(glyph);
        float fsz = (glen >= 3) ? (9.5f * dpi)
                  : (glen == 2) ? (11.0f * dpi)
                  : ((id == ActionId::Ocr || id == ActionId::Translate || id == ActionId::QrScan ||
                      id == ActionId::ScrollCapture || id == ActionId::Pin || id == ActionId::Save)
                     ? 12.5f * dpi : 15.0f * dpi);
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     fsz, L"zh-CN", &fmt))) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            rt_->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), fmt.Get(), rc, br.Get());
        }
        break;
    }
    default:
        break;
    }
}

void OverlayWindow::drawMagnifier(float dpi) {
    // 仅在未确认选区或拖拽选区/缩放手柄时显示放大镜
    if (hasSelection_ && dragMode_ != DragMode::NewSelection && dragMode_ != DragMode::ResizeSelection) return;

    constexpr int kCells = 11;
    const float cellPx = std::round(12.0f * dpi);
    const float magW = kCells * cellPx; // 132px @100% DPI，足够舒适展示 HEX/RGB 与提示
    const float infoH = 56.0f * dpi;
    const float totalH = magW + infoH;
    const float offset = 18.0f * dpi;

    POINT screenPt{ lastMousePt_.x + virtualBounds_.left, lastMousePt_.y + virtualBounds_.top };
    RECT mon = getMonitorRectForPoint(screenPt, virtualBounds_);

    float mx = lastMousePt_.x + offset;
    float my = lastMousePt_.y + offset;
    if (mx + magW > mon.right - 8) mx = lastMousePt_.x - offset - magW;
    if (my + totalH > mon.bottom - 8) my = lastMousePt_.y - offset - totalH;

    ComPtr<ID2D1SolidColorBrush> bgBr, borderBr, textBr, dimBr, accentBr, swatchBr;
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x111827, 0.94f), &bgBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0xFFFFFF, 0.85f), &borderBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &textBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x94A3B8, 0.95f), &dimBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.95f), &accentBr);

    D2D1_RECT_F box = D2D1::RectF(mx, my, mx + magW, my + totalH);
    rt_->FillRectangle(box, bgBr.Get());

    const int half = kCells / 2;
    D2D1_RECT_F srcRc = D2D1::RectF(
        static_cast<float>(lastMousePt_.x - half),
        static_cast<float>(lastMousePt_.y - half),
        static_cast<float>(lastMousePt_.x + half + 1),
        static_cast<float>(lastMousePt_.y + half + 1));
    rt_->DrawBitmap(screenBmp_.Get(), D2D1::RectF(mx, my, mx + magW, my + magW),
                    1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, srcRc);

    // 中心十字准星
    float cx = mx + half * cellPx;
    float cy = my + half * cellPx;
    rt_->DrawRectangle(D2D1::RectF(cx, cy, cx + cellPx, cy + cellPx), accentBr.Get(), 1.5f * dpi);
    rt_->DrawRectangle(box, borderBr.Get(), 1.0f * dpi);

    // 像素颜色与坐标信息（支持按 Shift 在 HEX / RGB 之间实时切换）
    uint32_t px = screenImg_.pixelAt(lastMousePt_.x, lastMousePt_.y);
    int b = px & 0xFF, g = (px >> 8) & 0xFF, r = (px >> 16) & 0xFF;
    uint32_t rgbVal = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
    rt_->CreateSolidColorBrush(colorFromRGB(rgbVal), &swatchBr);

    const float padX = 7.0f * dpi;
    const float yBase = my + magW + 4.0f * dpi;

    // 1) 当前取色实心色块 + 坐标
    D2D1_RECT_F swRc = D2D1::RectF(mx + padX, yBase + 2.0f * dpi, mx + padX + 11.0f * dpi, yBase + 13.0f * dpi);
    if (swatchBr) {
        rt_->FillRectangle(swRc, swatchBr.Get());
        rt_->DrawRectangle(swRc, borderBr.Get(), 0.8f * dpi);
    }

    ComPtr<IDWriteTextFormat> monoFmt, hintFmt;
    if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                 10.5f * dpi, L"en-US", &monoFmt))) {
        monoFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        wchar_t posBuf[48]{};
        swprintf_s(posBuf, L"%d, %d", lastMousePt_.x, lastMousePt_.y);
        rt_->DrawTextW(posBuf, static_cast<UINT32>(wcslen(posBuf)), monoFmt.Get(),
                       D2D1::RectF(swRc.right + 6.0f * dpi, yBase, mx + magW - padX, yBase + 16.0f * dpi),
                       dimBr.Get());

        // 2) 当前选中格式色值（HEX 或 RGB）
        wchar_t colBuf[48]{};
        if (colorPickerRgb_) {
            swprintf_s(colBuf, L"RGB: %d,%d,%d", r, g, b);
        } else {
            swprintf_s(colBuf, L"HEX: #%02X%02X%02X", r, g, b);
        }
        rt_->DrawTextW(colBuf, static_cast<UINT32>(wcslen(colBuf)), monoFmt.Get(),
                       D2D1::RectF(mx + padX, yBase + 17.0f * dpi, mx + magW - padX, yBase + 34.0f * dpi),
                       textBr.Get());
    }

    // 3) 底部快捷提示：C 复制 · Shift 切换
    if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                 9.5f * dpi, L"zh-CN", &hintFmt))) {
        hintFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        const wchar_t* hint = tr(StrId::MagColorHint);
        rt_->DrawTextW(hint, static_cast<UINT32>(wcslen(hint)), hintFmt.Get(),
                       D2D1::RectF(mx + padX, yBase + 35.0f * dpi, mx + magW - padX, my + totalH - 2.0f * dpi),
                       accentBr.Get());
    }
}

void OverlayWindow::drawSelectionChrome(float dpi) {
    RECT activeRc = hasSelection_ ? selRect_ : (hasHoverWin_ ? hoverWinRect_ : RECT{});
    if (rectW(activeRc) <= 0 || rectH(activeRc) <= 0) return;

    ComPtr<ID2D1SolidColorBrush> borderBr, whiteBr, pillBgBr;
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &borderBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &whiteBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.86f), &pillBgBr);

    D2D1_RECT_F r = D2D1::RectF((float)activeRc.left, (float)activeRc.top,
                                (float)activeRc.right, (float)activeRc.bottom);
    rt_->DrawRectangle(r, borderBr.Get(), (hasSelection_ ? 1.5f : 2.5f) * dpi);

    // 8 个缩放控制点
    if (hasSelection_) {
        const float hs = 3.5f * dpi;
        const float mx = (r.left + r.right) * 0.5f;
        const float my = (r.top + r.bottom) * 0.5f;
        const D2D1_POINT_2F pts[8] = {
            { r.left, r.top }, { mx, r.top }, { r.right, r.top }, { r.right, my },
            { r.right, r.bottom }, { mx, r.bottom }, { r.left, r.bottom }, { r.left, my }
        };
        for (const auto& p : pts) {
            D2D1_RECT_F hr = D2D1::RectF(p.x - hs, p.y - hs, p.x + hs, p.y + hs);
            rt_->FillRectangle(hr, whiteBr.Get());
            rt_->DrawRectangle(hr, borderBr.Get(), 1.2f * dpi);
        }
    }

    // 顶部尺寸胶囊
    wchar_t sizeText[64]{};
    swprintf_s(sizeText, L"%d × %d", rectW(activeRc), rectH(activeRc));
    const float pillW = 96.0f * dpi;
    const float pillH = 24.0f * dpi;
    float py = r.top - pillH - 6.0f * dpi;
    if (py < 4.0f) py = r.top + 6.0f * dpi;
    D2D1_RECT_F pill = D2D1::RectF(r.left, py, r.left + pillW, py + pillH);
    rt_->FillRoundedRectangle(D2D1::RoundedRect(pill, 5.0f * dpi, 5.0f * dpi), pillBgBr.Get());

    ComPtr<IDWriteTextFormat> fmt;
    if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                 12.0f * dpi, L"en-US", &fmt))) {
        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        rt_->DrawTextW(sizeText, static_cast<UINT32>(wcslen(sizeText)), fmt.Get(), pill, whiteBr.Get());
    }
}

void OverlayWindow::drawToolbar(float dpi) {
    if (!hasSelection_ || mainButtons_.empty()) return;

    ComPtr<ID2D1SolidColorBrush> barBg, barBorder, hoverBg, activeBg;
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x1E293B, 0.94f), &barBg);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.85f), &barBorder);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x334155, 0.95f), &hoverBg);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x0284C7, 0.95f), &activeBg);

    auto isToolActive = [&](ActionId id) -> bool {
        return (id == ActionId::GroupShape && (activeTool_ == ToolType::Rect || activeTool_ == ToolType::Ellipse ||
                                               activeTool_ == ToolType::Line || activeTool_ == ToolType::Arrow)) ||
               (id == ActionId::GroupBrush && (activeTool_ == ToolType::Pen || activeTool_ == ToolType::Highlighter)) ||
               (id == ActionId::GroupMask  && (activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur)) ||
               (id == ActionId::ToolRect        && activeTool_ == ToolType::Rect) ||
               (id == ActionId::ToolEllipse     && activeTool_ == ToolType::Ellipse) ||
               (id == ActionId::ToolLine        && activeTool_ == ToolType::Line) ||
               (id == ActionId::ToolArrow       && activeTool_ == ToolType::Arrow) ||
               (id == ActionId::ToolPen         && activeTool_ == ToolType::Pen) ||
               (id == ActionId::ToolHighlighter && activeTool_ == ToolType::Highlighter) ||
               (id == ActionId::ToolMosaic      && activeTool_ == ToolType::Mosaic) ||
               (id == ActionId::ToolBlur        && activeTool_ == ToolType::Blur) ||
               (id == ActionId::ToolMagnifier   && activeTool_ == ToolType::Magnifier) ||
               (id == ActionId::ToolStep        && activeTool_ == ToolType::Step) ||
               (id == ActionId::ToolText        && activeTool_ == ToolType::Text);
    };

    rt_->FillRoundedRectangle(D2D1::RoundedRect(mainBarRect_, 8.0f * dpi, 8.0f * dpi), barBg.Get());
    rt_->DrawRoundedRectangle(D2D1::RoundedRect(mainBarRect_, 8.0f * dpi, 8.0f * dpi), barBorder.Get(), 1.0f * dpi);

    ComPtr<ID2D1SolidColorBrush> badgeBr, badgeActiveBr;
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x94A3B8, 0.90f), &badgeBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0xE0F2FE, 0.95f), &badgeActiveBr);

    for (size_t i = 0; i < mainButtons_.size(); ++i) {
        const auto& b = mainButtons_[i];
        bool active = isToolActive(b.id);
        bool hovered = (hoverBarIdx_ == 0 && hoverBtnIdx_ == static_cast<int>(i));
        if (active) {
            rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 5.0f * dpi, 5.0f * dpi), activeBg.Get());
        } else if (hovered) {
            rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 5.0f * dpi, 5.0f * dpi), hoverBg.Get());
        }

        D2D1_COLOR_F iconCol = D2D1::ColorF(0xF1F5F9);
        if (b.id == ActionId::CopyOk) iconCol = D2D1::ColorF(0x4ADE80);
        else if (b.id == ActionId::Cancel) iconCol = D2D1::ColorF(0xF87171);
        else if (b.id == ActionId::Ocr && ocrBusy_) iconCol = D2D1::ColorF(0x38BDF8);
        else if (b.id == ActionId::Translate && translateBusy_) iconCol = D2D1::ColorF(0x38BDF8);
        else if (b.id == ActionId::Undo && !doc_.canUndo()) iconCol = D2D1::ColorF(0x64748B);
        else if (b.id == ActionId::Redo && !doc_.canRedo()) iconCol = D2D1::ColorF(0x64748B);

        drawToolIcon(b.id, b.rect, iconCol, dpi);

        // 含子工具的分组按钮在右下角画微小圆点角标
        if (b.id == ActionId::GroupShape || b.id == ActionId::GroupBrush || b.id == ActionId::GroupMask) {
            rt_->FillEllipse(D2D1::Ellipse(
                D2D1::Point2F(b.rect.right - 4.0f * dpi, b.rect.bottom - 4.0f * dpi),
                1.6f * dpi, 1.6f * dpi), active ? badgeActiveBr.Get() : badgeBr.Get());
        }
    }

    // 二级属性栏（粗细/字号拖动条 + 配色 + 文字样式）
    if (subBarRect_.right > subBarRect_.left) {
        rt_->FillRoundedRectangle(D2D1::RoundedRect(subBarRect_, 7.0f * dpi, 7.0f * dpi), barBg.Get());
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(subBarRect_, 7.0f * dpi, 7.0f * dpi), barBorder.Get(), 1.0f * dpi);

        ComPtr<ID2D1SolidColorBrush> dotBr, ringBr;
        rt_->CreateSolidColorBrush(D2D1::ColorF(0xE2E8F0), &dotBr);
        rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8), &ringBr);

        ComPtr<IDWriteTextFormat> lblFmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     11.5f * dpi, L"zh-CN", &lblFmt))) {
            lblFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            lblFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        const bool hasSel = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()));
        const bool selIsText = hasSel && doc_.items()[selectedItem_].type == ToolType::Text;
        bool curBold    = textEditing_ ? textBold_    : (selIsText ? doc_.items()[selectedItem_].bold    : activeBold_);
        bool curItalic  = textEditing_ ? textItalic_  : (selIsText ? doc_.items()[selectedItem_].italic  : activeItalic_);
        bool curOutline = textEditing_ ? textOutline_ : (selIsText ? doc_.items()[selectedItem_].outline : activeOutline_);
        uint32_t curCol = textEditing_ ? textColor_   : (hasSel ? doc_.items()[selectedItem_].colorRgb : activeColor_);

        auto drawCustomColorWheel = [&](float cx, float cy, float r, uint32_t selectedRgb, bool isCustomSelected) {
            // 四色象限色环 + 中心显示当前色，直观辨识“自选颜色”
            const uint32_t segCols[4] = { 0xEF4444, 0xF59E0B, 0x22C55E, 0x3B82F6 };
            const float off = r * 0.36f;
            const float sr = r * 0.45f;
            const D2D1_POINT_2F offs[4] = { {-off, -off}, {off, -off}, {off, off}, {-off, off} };
            for (int k = 0; k < 4; ++k) {
                ComPtr<ID2D1SolidColorBrush> sb;
                rt_->CreateSolidColorBrush(colorFromRGB(segCols[k]), &sb);
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + offs[k].x, cy + offs[k].y), sr, sr), sb.Get());
            }
            ComPtr<ID2D1SolidColorBrush> midBr;
            rt_->CreateSolidColorBrush(colorFromRGB(selectedRgb), &midBr);
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r * 0.48f, r * 0.48f), midBr.Get());
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 1.2f * dpi, r + 1.2f * dpi),
                             isCustomSelected ? ringBr.Get() : dotBr.Get(),
                             isCustomSelected ? (1.9f * dpi) : (1.0f * dpi));
        };

        auto isInPalette = [](uint32_t rgb, const uint32_t pal[7]) {
            for (int k = 0; k < 7; ++k) if (pal[k] == rgb) return true;
            return false;
        };

        // 统一的 SnowAir 风格水平拖动条（底轨 + 左侧绿色填充 + 圆形滑块 + 右侧数值读数）
        auto drawSlider = [&](const D2D1_RECT_F& track, const D2D1_RECT_F& hostBar,
                              float curVal, float minVal, float maxVal, bool active, bool isZoom = false) {
            if (track.right <= track.left) return;
            float clamped = std::clamp(curVal, minVal, maxVal);
            float ratio = (clamped - minVal) / (maxVal - minVal);
            float thumbX = track.left + (track.right - track.left) * ratio;
            float midY = (track.top + track.bottom) * 0.5f;
            float trR = (track.bottom - track.top) * 0.5f;

            ComPtr<ID2D1SolidColorBrush> railBr, fillBr, thumbBr;
            rt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.95f), &railBr);
            rt_->CreateSolidColorBrush(D2D1::ColorF(0x22C55E, 0.98f), &fillBr);
            rt_->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &thumbBr);

            rt_->FillRoundedRectangle(D2D1::RoundedRect(track, trR, trR), railBr.Get());
            D2D1_RECT_F filled = D2D1::RectF(track.left, track.top,
                                             std::max(track.left + trR * 2.0f, thumbX), track.bottom);
            rt_->FillRoundedRectangle(D2D1::RoundedRect(filled, trR, trR), fillBr.Get());

            float thumbR = active ? (7.2f * dpi) : (6.2f * dpi);
            if (active) {
                ComPtr<ID2D1SolidColorBrush> haloBr;
                rt_->CreateSolidColorBrush(D2D1::ColorF(0x22C55E, 0.30f), &haloBr);
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR + 3.0f * dpi, thumbR + 3.0f * dpi), haloBr.Get());
            }
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR, thumbR), thumbBr.Get());
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, midY), thumbR, thumbR), fillBr.Get(), 1.6f * dpi);

            wchar_t valBuf[16]{};
            if (isZoom) swprintf_s(valBuf, L"%.1fx", clamped);
            else        swprintf_s(valBuf, L"%d", static_cast<int>(std::lround(clamped)));
            if (lblFmt) {
                D2D1_RECT_F vr = D2D1::RectF(track.right + 8.0f * dpi, hostBar.top,
                                             hostBar.right - 6.0f * dpi, hostBar.bottom);
                rt_->DrawTextW(valBuf, static_cast<UINT32>(wcslen(valBuf)), lblFmt.Get(), vr, dotBr.Get());
            }
        };

        for (size_t i = 0; i < subButtons_.size(); ++i) {
            const auto& b = subButtons_[i];
            float cx = (b.rect.left + b.rect.right) * 0.5f;
            float cy = (b.rect.top + b.rect.bottom) * 0.5f;
            bool hov = (hoverBarIdx_ == 1 && hoverBtnIdx_ == static_cast<int>(i));
            if (b.id == ActionId::ToolRect || b.id == ActionId::ToolEllipse ||
                b.id == ActionId::ToolLine || b.id == ActionId::ToolArrow ||
                b.id == ActionId::ToolPen || b.id == ActionId::ToolHighlighter ||
                b.id == ActionId::ToolMosaic || b.id == ActionId::ToolBlur ||
                b.id == ActionId::MaskBrush || b.id == ActionId::MaskRect) {
                ToolType curT = (activeTool_ != ToolType::None) ? activeTool_
                              : (hasSel ? doc_.items()[selectedItem_].type : ToolType::None);
                bool curBrush = (activeTool_ != ToolType::None || !hasSel)
                              ? maskBrushMode_
                              : !doc_.items()[selectedItem_].points.empty();
                bool on = (b.id == ActionId::ToolRect        && curT == ToolType::Rect) ||
                          (b.id == ActionId::ToolEllipse     && curT == ToolType::Ellipse) ||
                          (b.id == ActionId::ToolLine        && curT == ToolType::Line) ||
                          (b.id == ActionId::ToolArrow       && curT == ToolType::Arrow) ||
                          (b.id == ActionId::ToolPen         && curT == ToolType::Pen) ||
                          (b.id == ActionId::ToolHighlighter && curT == ToolType::Highlighter) ||
                          (b.id == ActionId::ToolMosaic      && curT == ToolType::Mosaic) ||
                          (b.id == ActionId::ToolBlur        && curT == ToolType::Blur) ||
                          (b.id == ActionId::MaskBrush       && curBrush) ||
                          (b.id == ActionId::MaskRect        && !curBrush);
                if (on) rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), activeBg.Get());
                else if (hov) rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), hoverBg.Get());
                drawToolIcon(b.id, b.rect, D2D1::ColorF(0xF1F5F9), dpi);
            } else if (b.id == ActionId::TextFont) {
                ComPtr<ID2D1SolidColorBrush> boxBg, boxBd, arrowBr;
                rt_->CreateSolidColorBrush(hov ? D2D1::ColorF(0x334155, 0.98f) : D2D1::ColorF(0x0F172A, 0.60f), &boxBg);
                rt_->CreateSolidColorBrush(hov ? D2D1::ColorF(0x38BDF8, 0.95f) : D2D1::ColorF(0x64748B, 0.85f), &boxBd);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0xCBD5E1, 0.95f), &arrowBr);
                rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), boxBg.Get());
                rt_->DrawRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), boxBd.Get(), 1.0f * dpi);

                const std::wstring& curFam = textEditing_ ? textFontFamily_
                                           : (selIsText ? doc_.items()[selectedItem_].fontFamily : activeFontFamily_);
                std::wstring lbl = friendlyFontLabel(curFam);
                ComPtr<IDWriteTextFormat> ff;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                             11.5f * dpi, L"zh-CN", &ff))) {
                    ff->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                    ff->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    ff->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    ComPtr<IDWriteInlineObject> ellip;
                    if (SUCCEEDED(gfx().dwrite->CreateEllipsisTrimmingSign(ff.Get(), &ellip))) {
                        DWRITE_TRIMMING tr{};
                        tr.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
                        ff->SetTrimming(&tr, ellip.Get());
                    }
                    D2D1_RECT_F trc = D2D1::RectF(b.rect.left + 6.0f * dpi, b.rect.top,
                                                  b.rect.right - 16.0f * dpi, b.rect.bottom);
                    rt_->DrawTextW(lbl.c_str(), static_cast<UINT32>(lbl.size()), ff.Get(), trc, dotBr.Get());
                }
                // 右侧下拉小三角
                float ax = b.rect.right - 9.5f * dpi;
                float ay = cy - 1.5f * dpi;
                ComPtr<ID2D1PathGeometry> tri;
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                    sink->BeginFigure(D2D1::Point2F(ax - 3.2f * dpi, ay), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(ax + 3.2f * dpi, ay));
                    sink->AddLine(D2D1::Point2F(ax, ay + 3.8f * dpi));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    rt_->FillGeometry(tri.Get(), arrowBr.Get());
                }
            } else if (b.id == ActionId::TextBold || b.id == ActionId::TextItalic || b.id == ActionId::TextOutline) {
                bool on = (b.id == ActionId::TextBold && curBold) ||
                          (b.id == ActionId::TextItalic && curItalic) ||
                          (b.id == ActionId::TextOutline && curOutline);
                if (on) rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), activeBg.Get());
                else if (hov) rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), hoverBg.Get());

                const wchar_t* lbl = (b.id == ActionId::TextBold) ? L"B"
                                   : (b.id == ActionId::TextItalic) ? L"I" : tr(StrId::LblOutlineShort);
                ComPtr<IDWriteTextFormat> tf;
                DWRITE_FONT_WEIGHT fw = (b.id == ActionId::TextBold) ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_SEMI_BOLD;
                DWRITE_FONT_STYLE fs  = (b.id == ActionId::TextItalic) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
                float fsz = (b.id == ActionId::TextOutline) ? 12.0f * dpi : 13.5f * dpi;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, fw, fs,
                                                             DWRITE_FONT_STRETCH_NORMAL, fsz, L"zh-CN", &tf))) {
                    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    rt_->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), tf.Get(), b.rect, dotBr.Get());
                }
            } else if (b.id == ActionId::CustomColor) {
                drawCustomColorWheel(cx, cy, 7.2f * dpi, curCol, !isInPalette(curCol, kPalette));
            } else {
                ComPtr<ID2D1SolidColorBrush> cBr;
                rt_->CreateSolidColorBrush(colorFromRGB(b.colorRgb), &cBr);
                float r = 7.0f * dpi;
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), cBr.Get());
                if (curCol == b.colorRgb) {
                    rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 2.5f * dpi, r + 2.5f * dpi), ringBr.Get(), 1.8f * dpi);
                }
            }
        }

        // 绘制二级栏粗细/字号/放大倍率拖动条
        const bool subSlActive = (draggingSlider_ == ActiveSlider::SubSize || hoverSlider_ == ActiveSlider::SubSize);
        if (subSliderIsFont_) {
            float curFs = textEditing_ ? textFontSize_
                                       : (selIsText ? doc_.items()[selectedItem_].fontSize : activeFontSize_);
            drawSlider(subSliderTrack_, subBarRect_, curFs, kMinFontSize, kMaxFontSize, subSlActive);
        } else if (subSliderIsZoom_) {
            const bool selIsMag = hasSel && doc_.items()[selectedItem_].type == ToolType::Magnifier;
            float curZ = selIsMag ? doc_.items()[selectedItem_].zoom : activeZoom_;
            drawSlider(subSliderTrack_, subBarRect_, curZ, kMinZoom, kMaxZoom, subSlActive, true);
        } else {
            float curSw = (hasSel && !selIsText) ? doc_.items()[selectedItem_].strokeWidth : activeStrokeWidth_;
            drawSlider(subSliderTrack_, subBarRect_, curSw, kMinStrokeW, kMaxStrokeW, subSlActive);
        }

        // 三级描边专属属性栏（描边颜色 + 自选描边色 + 描边粗细拖动条）
        if (outlineBarRect_.right > outlineBarRect_.left) {
            rt_->FillRoundedRectangle(D2D1::RoundedRect(outlineBarRect_, 7.0f * dpi, 7.0f * dpi), barBg.Get());
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(outlineBarRect_, 7.0f * dpi, 7.0f * dpi), barBorder.Get(), 1.0f * dpi);

            if (lblFmt) {
                D2D1_RECT_F lr = D2D1::RectF(outlineBarRect_.left + 6.0f * dpi, outlineBarRect_.top,
                                             outlineBarRect_.left + 42.0f * dpi, outlineBarRect_.bottom);
                const wchar_t* outLbl = tr(StrId::LblOutline);
                rt_->DrawTextW(outLbl, static_cast<UINT32>(wcslen(outLbl)), lblFmt.Get(), lr, dotBr.Get());
            }

            uint32_t curOutCol = textEditing_ ? textOutlineColor_
                                              : (selIsText ? doc_.items()[selectedItem_].outlineColorRgb : activeOutlineColor_);
            float curOutW = textEditing_ ? textOutlineWidth_
                                         : (selIsText ? doc_.items()[selectedItem_].outlineWidth : activeOutlineWidth_);

            for (size_t i = 0; i < outlineButtons_.size(); ++i) {
                const auto& b = outlineButtons_[i];
                float cx = (b.rect.left + b.rect.right) * 0.5f;
                float cy = (b.rect.top + b.rect.bottom) * 0.5f;
                if (b.id == ActionId::OutlineCustomColor) {
                    drawCustomColorWheel(cx, cy, 7.2f * dpi, curOutCol, !isInPalette(curOutCol, kOutlinePalette));
                } else {
                    ComPtr<ID2D1SolidColorBrush> cBr;
                    rt_->CreateSolidColorBrush(colorFromRGB(b.colorRgb), &cBr);
                    float r = 7.0f * dpi;
                    rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), cBr.Get());
                    if (curOutCol == b.colorRgb) {
                        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r + 2.5f * dpi, r + 2.5f * dpi), ringBr.Get(), 1.8f * dpi);
                    }
                }
            }

            const bool outSlActive = (draggingSlider_ == ActiveSlider::OutlineWidth || hoverSlider_ == ActiveSlider::OutlineWidth);
            drawSlider(outlineSliderTrack_, outlineBarRect_, curOutW, kMinOutlineW, kMaxOutlineW, outSlActive);
        }
    }

    // 鼠标悬停在主工具栏、属性栏、描边栏按钮或拖动条上时，绘制名称与快捷键 Tooltip 胶囊
    const wchar_t* tipText = nullptr;
    D2D1_RECT_F tipAnchorRc{};
    const D2D1_RECT_F* hostBarPtr = &mainBarRect_;
    if (hoverBtnIdx_ >= 0) {
        if (hoverBarIdx_ == 0 && hoverBtnIdx_ < static_cast<int>(mainButtons_.size())) {
            tipText = mainButtons_[hoverBtnIdx_].tip;
            tipAnchorRc = mainButtons_[hoverBtnIdx_].rect;
            hostBarPtr = &mainBarRect_;
        } else if (hoverBarIdx_ == 1 && hoverBtnIdx_ < static_cast<int>(subButtons_.size())) {
            tipText = subButtons_[hoverBtnIdx_].tip;
            tipAnchorRc = subButtons_[hoverBtnIdx_].rect;
            hostBarPtr = &subBarRect_;
        } else if (hoverBarIdx_ == 2 && hoverBtnIdx_ < static_cast<int>(outlineButtons_.size())) {
            tipText = outlineButtons_[hoverBtnIdx_].tip;
            tipAnchorRc = outlineButtons_[hoverBtnIdx_].rect;
            hostBarPtr = &outlineBarRect_;
        }
    } else if (hoverSlider_ == ActiveSlider::SubSize && draggingSlider_ == ActiveSlider::None &&
               subSliderTrack_.right > subSliderTrack_.left) {
        tipText = subSliderIsFont_ ? tr(StrId::SliderFont)
                : subSliderIsZoom_ ? tr(StrId::SliderZoom)
                : subSliderIsMask_ ? tr(StrId::SliderMask)
                                   : tr(StrId::SliderStroke);
        tipAnchorRc = subSliderTrack_;
        hostBarPtr = &subBarRect_;
    } else if (hoverSlider_ == ActiveSlider::OutlineWidth && draggingSlider_ == ActiveSlider::None &&
               outlineSliderTrack_.right > outlineSliderTrack_.left) {
        tipText = tr(StrId::SliderOutline);
        tipAnchorRc = outlineSliderTrack_;
        hostBarPtr = &outlineBarRect_;
    }
    if (tipText && tipText[0] != L'\0') {
        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     12.0f * dpi, L"zh-CN", &fmt))) {
            UINT32 tlen = static_cast<UINT32>(wcslen(tipText));
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(gfx().dwrite->CreateTextLayout(tipText, tlen, fmt.Get(), 400.0f * dpi, 40.0f * dpi, &layout))) {
                DWRITE_TEXT_METRICS tm{};
                layout->GetMetrics(&tm);
                float padX = 9.0f * dpi;
                float padY = 4.0f * dpi;
                float tw = tm.widthIncludingTrailingWhitespace + padX * 2.0f;
                float th = tm.height + padY * 2.0f;

                POINT anchorScreen{ static_cast<int>(tipAnchorRc.left) + virtualBounds_.left,
                                    static_cast<int>(tipAnchorRc.top) + virtualBounds_.top };
                RECT mon = getMonitorRectForPoint(anchorScreen, virtualBounds_);

                float cx = (tipAnchorRc.left + tipAnchorRc.right) * 0.5f;
                float tx = std::clamp(cx - tw * 0.5f, static_cast<float>(mon.left) + 6.0f * dpi,
                                      std::max(static_cast<float>(mon.left) + 6.0f * dpi, static_cast<float>(mon.right) - tw - 6.0f * dpi));
                const D2D1_RECT_F& hostBar = *hostBarPtr;
                float ty = hostBar.top - th - 6.0f * dpi;
                if (ty < mon.top + 4.0f * dpi) {
                    ty = hostBar.bottom + 6.0f * dpi;
                }

                D2D1_RECT_F tr = D2D1::RectF(tx, ty, tx + tw, ty + th);
                ComPtr<ID2D1SolidColorBrush> tipBg, tipFg;
                rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.96f), &tipBg);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &tipFg);
                rt_->FillRoundedRectangle(D2D1::RoundedRect(tr, 5.0f * dpi, 5.0f * dpi), tipBg.Get());
                rt_->DrawRoundedRectangle(D2D1::RoundedRect(tr, 5.0f * dpi, 5.0f * dpi), barBorder.Get(), 1.0f * dpi);
                rt_->DrawTextLayout(D2D1::Point2F(tx + padX, ty + padY), layout.Get(), tipFg.Get());
            }
        }
    }
}

void OverlayWindow::render() {
    if (!ensureRenderTarget()) return;

    POINT screenPt{ lastMousePt_.x + virtualBounds_.left, lastMousePt_.y + virtualBounds_.top };
    float dpi = getDpiScaleForPoint(screenPt);
    layoutToolbars(dpi);

    rt_->BeginDraw();
    const float W = static_cast<float>(screenImg_.width);
    const float H = static_cast<float>(screenImg_.height);
    rt_->DrawBitmap(screenBmp_.Get(), D2D1::RectF(0, 0, W, H));

    // 四块暗色遮罩挖空选区（零复杂几何运算，性能极致）
    ComPtr<ID2D1SolidColorBrush> maskBr;
    rt_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f), &maskBr);
    RECT hole = hasSelection_ ? selRect_ : (hasHoverWin_ ? hoverWinRect_ : RECT{});
    if (rectW(hole) > 0 && rectH(hole) > 0) {
        rt_->FillRectangle(D2D1::RectF(0, 0, W, (float)hole.top), maskBr.Get());
        rt_->FillRectangle(D2D1::RectF(0, (float)hole.bottom, W, H), maskBr.Get());
        rt_->FillRectangle(D2D1::RectF(0, (float)hole.top, (float)hole.left, (float)hole.bottom), maskBr.Get());
        rt_->FillRectangle(D2D1::RectF((float)hole.right, (float)hole.top, W, (float)hole.bottom), maskBr.Get());
    } else {
        rt_->FillRectangle(D2D1::RectF(0, 0, W, H), maskBr.Get());
    }

    // 裁剪在选区内绘制全部矢量图元
    if (hasSelection_ && rectW(selRect_) > 0 && rectH(selRect_) > 0) {
        D2D1_RECT_F clip = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                       (float)selRect_.right, (float)selRect_.bottom);
        rt_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        for (int i = 0; i < static_cast<int>(doc_.items().size()); ++i) {
            if (textEditing_ && i == editingTextIdx_) continue; // 正在编辑的原文字由直绘编辑器呈现
            bool highlight = (i == selectedItem_) || (i == hoverItem_ && dragMode_ == DragMode::None);
            AnnotationDocument::drawItem(rt_.Get(), screenImg_, doc_.items()[i],
                                         highlight, D2D1::Point2F(0, 0));
        }
        if (hasDraft_) {
            AnnotationDocument::drawItem(rt_.Get(), screenImg_, draftItem_, false, D2D1::Point2F(0, 0));
        }
        if (textEditing_) {
            drawActiveTextEdit(dpi);
        }
        // 马赛克/模糊涂抹模式：在选区内实时绘制圆形笔刷预览圈
        if ((activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur) && maskBrushMode_ &&
            !textEditing_ && hoverBtnIdx_ < 0 && hoverSlider_ == ActiveSlider::None &&
            PtInRect(&selRect_, lastMousePt_)) {
            float r = maskBrushDiameter(activeStrokeWidth_) * 0.5f;
            D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F((float)lastMousePt_.x, (float)lastMousePt_.y), r, r);
            ComPtr<ID2D1SolidColorBrush> outerBr, innerBr;
            if (SUCCEEDED(rt_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.60f), &outerBr)) &&
                SUCCEEDED(rt_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), &innerBr))) {
                rt_->DrawEllipse(el, outerBr.Get(), 2.4f * dpi);
                rt_->DrawEllipse(el, innerBr.Get(), 1.2f * dpi);
            }
        }
        rt_->PopAxisAlignedClip();
    }

    if ((ocrBusy_ || translateBusy_) && hasSelection_) {
        float cx = (selRect_.left + selRect_.right) * 0.5f;
        float cy = (selRect_.top + selRect_.bottom) * 0.5f;
        float bw = 182.0f * dpi, bh = 34.0f * dpi;
        D2D1_RECT_F br = D2D1::RectF(cx - bw * 0.5f, cy - bh * 0.5f, cx + bw * 0.5f, cy + bh * 0.5f);
        ComPtr<ID2D1SolidColorBrush> bg, fg;
        rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.90f), &bg);
        rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &fg);
        rt_->FillRoundedRectangle(D2D1::RoundedRect(br, 8.0f * dpi, 8.0f * dpi), bg.Get());
        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     13.0f * dpi, L"zh-CN", &fmt))) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const wchar_t* msg = translateBusy_ ? tr(StrId::StatusTransBusy) : tr(StrId::StatusOcrBusy);
            rt_->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), fmt.Get(), br, fg.Get());
        }
    }

    drawSelectionChrome(dpi);
    drawToolbar(dpi);
    drawMagnifier(dpi);

    // 短暂 Toast 提示（如已复制色值）
    if (!toastText_.empty() && GetTickCount64() < toastUntil_) {
        RECT mon = getMonitorRectForPoint(screenPt, virtualBounds_);
        float tw = 210.0f * dpi, th = 32.0f * dpi;
        float tx = (mon.left + mon.right - tw) * 0.5f;
        float ty = mon.top + 36.0f * dpi;
        ComPtr<ID2D1SolidColorBrush> bg, fg;
        rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.92f), &bg);
        rt_->CreateSolidColorBrush(D2D1::ColorF(0x4ADE80, 1.0f), &fg);
        D2D1_RECT_F tr = D2D1::RectF(tx, ty, tx + tw, ty + th);
        rt_->FillRoundedRectangle(D2D1::RoundedRect(tr, 8.0f * dpi, 8.0f * dpi), bg.Get());
        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     13.0f * dpi, L"zh-CN", &fmt))) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            rt_->DrawTextW(toastText_.c_str(), static_cast<UINT32>(toastText_.size()), fmt.Get(), tr, fg.Get());
        }
    }

    HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        discardRenderTarget();
    }
    // 选区拖拽/缩放期间把 OCR/翻译面板跟随合并到每帧渲染末尾，消除 1000Hz WM_MOUSEMOVE 同步重排卡顿
    if (ocrPanelSyncPending_) {
        ocrPanelSyncPending_ = false;
        if (hasSelection_ && isOcrResultPanelOpen()) {
            bool live = (dragMode_ == DragMode::MoveSelection || dragMode_ == DragMode::ResizeSelection);
            repositionOcrResultPanel(selRectScreen(), live);
        }
    }
}

void OverlayWindow::measureActiveText(D2D1_RECT_F& outBox, D2D1_POINT_2F& outCaret, float& outLineH) const {
    outLineH = std::max(16.0f, textFontSize_ * 1.32f);
    size_t caretPos = std::min(textCaret_, textBuf_.size());
    std::wstring full = textBuf_.substr(0, caretPos) + imeCompStr_ + textBuf_.substr(caretPos);
    size_t visualCaret = caretPos + imeCompStr_.size();

    if (full.empty() || !gfx().init()) {
        outCaret = textPos_;
        outBox = D2D1::RectF(textPos_.x, textPos_.y, textPos_.x + 12.0f, textPos_.y + outLineH);
        return;
    }

    auto layout = AnnotationDocument::createTextLayout(full, textFontSize_, textBold_, textItalic_, textFontFamily_);
    if (!layout) {
        outCaret = textPos_;
        outBox = D2D1::RectF(textPos_.x, textPos_.y, textPos_.x + 40.0f, textPos_.y + outLineH);
        return;
    }

    DWRITE_TEXT_METRICS tm{};
    layout->GetMetrics(&tm);
    float boxW = std::max(12.0f, tm.widthIncludingTrailingWhitespace);
    float boxH = std::max(outLineH, tm.height);
    outBox = D2D1::RectF(textPos_.x, textPos_.y, textPos_.x + boxW, textPos_.y + boxH);

    // 精准获取任意 visualCaret 位置的光标坐标
    float px = 0.0f, py = 0.0f;
    DWRITE_HIT_TEST_METRICS htm{};
    if (visualCaret == 0) {
        if (SUCCEEDED(layout->HitTestTextPosition(0, FALSE, &px, &py, &htm))) {
            outLineH = std::max(14.0f, htm.height);
            outCaret = D2D1::Point2F(textPos_.x + px, textPos_.y + py);
        } else {
            outCaret = textPos_;
        }
    } else if (visualCaret == full.size() && full.back() == L'\n') {
        DWRITE_LINE_METRICS lineMetrics[64]{};
        UINT32 lineCnt = 0;
        if (SUCCEEDED(layout->GetLineMetrics(lineMetrics, 64, &lineCnt)) && lineCnt > 0) {
            outLineH = lineMetrics[lineCnt - 1].height;
        }
        outCaret = D2D1::Point2F(textPos_.x, textPos_.y + std::max(0.0f, tm.height - outLineH));
    } else if (visualCaret < full.size()) {
        if (SUCCEEDED(layout->HitTestTextPosition(static_cast<UINT32>(visualCaret), FALSE, &px, &py, &htm))) {
            outLineH = std::max(14.0f, htm.height);
            outCaret = D2D1::Point2F(textPos_.x + px, textPos_.y + py);
        } else {
            outCaret = textPos_;
        }
    } else {
        if (SUCCEEDED(layout->HitTestTextPosition(static_cast<UINT32>(full.size() - 1), TRUE, &px, &py, &htm))) {
            outLineH = std::max(14.0f, htm.height);
            outCaret = D2D1::Point2F(textPos_.x + px, textPos_.y + py);
        } else {
            outCaret = D2D1::Point2F(textPos_.x + boxW, textPos_.y);
        }
    }
}

size_t OverlayWindow::hitTestActiveTextPos(POINT pt) const {
    if (textBuf_.empty() || !gfx().init()) return 0;
    auto layout = AnnotationDocument::createTextLayout(textBuf_, textFontSize_, textBold_, textItalic_, textFontFamily_);
    if (!layout) return textBuf_.size();
    BOOL isTrailing = FALSE, isInside = FALSE;
    DWRITE_HIT_TEST_METRICS htm{};
    if (FAILED(layout->HitTestPoint(static_cast<float>(pt.x) - textPos_.x,
                                    static_cast<float>(pt.y) - textPos_.y,
                                    &isTrailing, &isInside, &htm))) {
        return textBuf_.size();
    }
    size_t pos = htm.textPosition + (isTrailing ? htm.length : 0);
    return std::min(pos, textBuf_.size());
}

bool OverlayWindow::deleteActiveTextSelection() {
    size_t a = std::min(textAnchor_, textCaret_);
    size_t b = std::max(textAnchor_, textCaret_);
    if (a == b || a > textBuf_.size()) return false;
    b = std::min(b, textBuf_.size());
    textBuf_.erase(a, b - a);
    textCaret_ = textAnchor_ = a;
    return true;
}

void OverlayWindow::insertActiveText(const std::wstring& s) {
    deleteActiveTextSelection();
    if (s.empty()) return;
    textCaret_ = std::min(textCaret_, textBuf_.size());
    textBuf_.insert(textCaret_, s);
    textCaret_ += s.size();
    textAnchor_ = textCaret_;
}

void OverlayWindow::updateTextCaret() {
    if (!textEditing_ || !hwnd_) return;
    D2D1_RECT_F box{};
    D2D1_POINT_2F caret{};
    float lh = textFontSize_ * 1.32f;
    measureActiveText(box, caret, lh);

    int cx = static_cast<int>(std::lround(caret.x));
    int cy = static_cast<int>(std::lround(caret.y));
    int ilh = std::max(12, static_cast<int>(std::lround(lh)));

    SetCaretPos(cx, cy);
    caretVisible_ = true;
    UINT blink = GetCaretBlinkTime();
    if (blink > 0 && blink != INFINITE) {
        SetTimer(hwnd_, kTimerCaret, blink, nullptr);
    }

    // 同步中文 IME 组词窗与候选条到精准光标位置（参考 sniplite ove_caret_place）
    if (HIMC himc = ImmGetContext(hwnd_)) {
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = POINT{ cx, cy };
        ImmSetCompositionWindow(himc, &cf);

        CANDIDATEFORM cand{};
        cand.dwIndex = 0;
        cand.dwStyle = CFS_CANDIDATEPOS;
        cand.ptCurrentPos = POINT{ cx, cy + ilh };
        ImmSetCandidateWindow(himc, &cand);

        LOGFONTW lf{};
        lf.lfHeight = -static_cast<LONG>(std::lround(textFontSize_));
        lf.lfWeight = FW_SEMIBOLD;
        lf.lfCharSet = DEFAULT_CHARSET;
        lstrcpynW(lf.lfFaceName, textFontFamily_.empty() ? L"Microsoft YaHei UI" : textFontFamily_.c_str(), LF_FACESIZE);
        ImmSetCompositionFontW(himc, &lf);

        ImmReleaseContext(hwnd_, himc);
    }
}

void OverlayWindow::drawActiveTextEdit(float dpi) {
    D2D1_RECT_F box{};
    D2D1_POINT_2F caret{};
    float lh = textFontSize_ * 1.32f;
    measureActiveText(box, caret, lh);

    // 柔和虚线外框（无底色遮挡，完全所见即所得）
    D2D1_RECT_F frame = D2D1::RectF(box.left - 6.0f * dpi, box.top - 4.0f * dpi,
                                    box.right + 8.0f * dpi, box.bottom + 4.0f * dpi);
    ComPtr<ID2D1SolidColorBrush> frameBr, textBr, shadowBr, compBr;
    ComPtr<ID2D1StrokeStyle> dashStyle;
    D2D1_STROKE_STYLE_PROPERTIES dsp = D2D1::StrokeStyleProperties();
    dsp.dashStyle = D2D1_DASH_STYLE_DASH;
    gfx().d2d->CreateStrokeStyle(dsp, nullptr, 0, &dashStyle);

    rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.90f), &frameBr);
    rt_->CreateSolidColorBrush(colorFromRGB(textColor_), &textBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.45f), &shadowBr);
    rt_->CreateSolidColorBrush(colorFromRGB(textColor_, 0.78f), &compBr);

    rt_->DrawRectangle(frame, frameBr.Get(), 1.2f * dpi, dashStyle.Get());

    size_t caretPos = std::min(textCaret_, textBuf_.size());
    std::wstring full = textBuf_.substr(0, caretPos) + imeCompStr_ + textBuf_.substr(caretPos);
    if (!full.empty()) {
        auto layout = AnnotationDocument::createTextLayout(full, textFontSize_, textBold_, textItalic_, textFontFamily_);
        if (layout) {
            // 绘制选区蓝色半透明高亮底色
            if (imeCompStr_.empty() && textAnchor_ != textCaret_) {
                size_t selStart = std::min(textAnchor_, textCaret_);
                size_t selLen   = std::max(textAnchor_, textCaret_) - selStart;
                UINT32 actual = 0;
                layout->HitTestTextRange(static_cast<UINT32>(selStart), static_cast<UINT32>(selLen),
                                         textPos_.x, textPos_.y, nullptr, 0, &actual);
                if (actual > 0) {
                    std::vector<DWRITE_HIT_TEST_METRICS> m(actual);
                    if (SUCCEEDED(layout->HitTestTextRange(static_cast<UINT32>(selStart), static_cast<UINT32>(selLen),
                                                           textPos_.x, textPos_.y, m.data(), actual, &actual))) {
                        ComPtr<ID2D1SolidColorBrush> selBg;
                        rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.38f), &selBg);
                        for (UINT32 i = 0; i < actual; ++i) {
                            rt_->FillRectangle(D2D1::RectF(m[i].left, m[i].top,
                                                           m[i].left + m[i].width, m[i].top + m[i].height),
                                               selBg.Get());
                        }
                    }
                }
            }
            // 未上屏的 IME 组词部分画下划线
            if (!imeCompStr_.empty()) {
                DWRITE_TEXT_RANGE compRange{
                    static_cast<UINT32>(caretPos),
                    static_cast<UINT32>(imeCompStr_.size())
                };
                layout->SetUnderline(TRUE, compRange);
            }
            AnnotationDocument::drawStyledText(rt_.Get(), layout.Get(), textPos_, textColor_,
                                               textOutline_, textOutlineColor_, textOutlineWidth_);
        }
    }

    // 右下角缩放手柄（按住可直接拉大拉小字号）
    {
        ComPtr<ID2D1SolidColorBrush> whiteBr;
        rt_->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &whiteBr);
        D2D1_ELLIPSE hdl = D2D1::Ellipse(D2D1::Point2F(frame.right, frame.bottom), 5.0f * dpi, 5.0f * dpi);
        rt_->FillEllipse(hdl, whiteBr.Get());
        rt_->DrawEllipse(hdl, frameBr.Get(), 1.8f * dpi);
    }

    // 绘制平滑闪烁竖线光标
    if (caretVisible_) {
        float cw = std::max(1.5f, 1.8f * dpi);
        rt_->DrawLine(D2D1::Point2F(caret.x, caret.y + 1.0f),
                      D2D1::Point2F(caret.x, caret.y + lh - 1.0f),
                      textBr.Get(), cw);
    }
}

void OverlayWindow::beginTextEdit(POINT pt, int existingIdx) {
    commitTextEdit(true);
    editingTextIdx_ = existingIdx;
    textEditing_ = true;
    imeCompStr_.clear();
    textSelecting_ = false;
    textMovingBox_ = false;
    textResizingBox_ = false;

    if (existingIdx >= 0 && existingIdx < static_cast<int>(doc_.items().size())) {
        const auto& a = doc_.items()[existingIdx];
        textBuf_ = a.text;
        textFontSize_ = a.fontSize;
        textFontFamily_ = a.fontFamily.empty() ? L"Microsoft YaHei UI" : a.fontFamily;
        activeFontFamily_ = textFontFamily_;
        textColor_ = a.colorRgb;
        textBold_ = a.bold;
        textItalic_ = a.italic;
        textOutline_ = a.outline;
        textOutlineColor_ = a.outlineColorRgb;
        textOutlineWidth_ = a.outlineWidth;
        textPos_ = a.start;
        textCaret_ = textBuf_.size();
        textAnchor_ = textCaret_;
    } else {
        textBuf_.clear();
        textCaret_ = 0;
        textAnchor_ = 0;
        textFontSize_ = activeFontSize_;
        textFontFamily_ = activeFontFamily_;
        textColor_ = activeColor_;
        textBold_ = activeBold_;
        textItalic_ = activeItalic_;
        textOutline_ = activeOutline_;
        textOutlineColor_ = activeOutlineColor_;
        textOutlineWidth_ = activeOutlineWidth_;
        // 垂直居中对齐鼠标点击点（参考 sniplite text_begin）
        float lh = textFontSize_ * 1.32f;
        textPos_ = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y) - lh * 0.5f);
    }

    if (savedImc_) {
        ImmAssociateContext(hwnd_, savedImc_);
    }
    CreateCaret(hwnd_, nullptr, 1, std::max(14, static_cast<int>(textFontSize_ * 1.3f)));
    updateTextCaret();
    SetFocus(hwnd_);
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void OverlayWindow::commitTextEdit(bool keep) {
    if (!textEditing_) return;
    textEditing_ = false;
    textSelecting_ = false;
    textMovingBox_ = false;
    imeCompStr_.clear();
    if (hwnd_) {
        KillTimer(hwnd_, kTimerCaret);
        DestroyCaret();
        ImmAssociateContext(hwnd_, nullptr);
    }

    // 判空：仅空白/换行视为空文本
    bool blank = true;
    for (wchar_t ch : textBuf_) {
        if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') { blank = false; break; }
    }

    if (keep) {
        if (editingTextIdx_ >= 0 && editingTextIdx_ < static_cast<int>(doc_.items().size())) {
            doc_.pushUndoSnapshot();
            if (blank) {
                doc_.itemsMut().erase(doc_.itemsMut().begin() + editingTextIdx_);
                selectedItem_ = -1;
            } else {
                auto& item = doc_.itemsMut()[editingTextIdx_];
                item.text = std::move(textBuf_);
                item.colorRgb = textColor_;
                item.fontSize = textFontSize_;
                item.fontFamily = textFontFamily_;
                item.bold = textBold_;
                item.italic = textItalic_;
                item.outline = textOutline_;
                item.outlineColorRgb = textOutlineColor_;
                item.outlineWidth = textOutlineWidth_;
                item.start = textPos_;
                item.end = textPos_;
                selectedItem_ = editingTextIdx_;
            }
        } else if (!blank) {
            doc_.pushUndoSnapshot();
            Annotation a;
            a.type = ToolType::Text;
            a.colorRgb = textColor_;
            a.fontSize = textFontSize_;
            a.fontFamily = textFontFamily_;
            a.bold = textBold_;
            a.italic = textItalic_;
            a.outline = textOutline_;
            a.outlineColorRgb = textOutlineColor_;
            a.outlineWidth = textOutlineWidth_;
            a.start = textPos_;
            a.end = textPos_;
            a.text = std::move(textBuf_);
            selectedItem_ = doc_.add(std::move(a));
        }
    }
    textBuf_.clear();
    editingTextIdx_ = -1;
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool OverlayWindow::pickCustomColor(uint32_t initialRgb, uint32_t& outRgb) {
    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = hwnd_;
    cc.lpCustColors = customColors_;
    cc.rgbResult = RGB((initialRgb >> 16) & 0xFF, (initialRgb >> 8) & 0xFF, initialRgb & 0xFF);
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;
    if (!ChooseColorW(&cc)) {
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        return false;
    }
    outRgb = (static_cast<uint32_t>(GetRValue(cc.rgbResult)) << 16) |
             (static_cast<uint32_t>(GetGValue(cc.rgbResult)) << 8) |
             static_cast<uint32_t>(GetBValue(cc.rgbResult));
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    if (textEditing_) updateTextCaret();
    return true;
}

void OverlayWindow::applySubSliderFromX(float x) {
    float span = subSliderTrack_.right - subSliderTrack_.left;
    if (span <= 1.0f) return;
    float t = std::clamp((x - subSliderTrack_.left) / span, 0.0f, 1.0f);

    if (subSliderIsFont_) {
        float val = std::clamp(std::round(kMinFontSize + t * (kMaxFontSize - kMinFontSize)), kMinFontSize, kMaxFontSize);
        activeFontSize_ = val;
        if (textEditing_) {
            textFontSize_ = val;
            updateTextCaret();
        } else if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                   doc_.items()[selectedItem_].type == ToolType::Text) {
            if (!sliderUndoPushed_) {
                doc_.pushUndoSnapshot();
                sliderUndoPushed_ = true;
            }
            doc_.itemsMut()[selectedItem_].fontSize = val;
        }
    } else if (subSliderIsZoom_) {
        float val = std::clamp(std::round((kMinZoom + t * (kMaxZoom - kMinZoom)) * 10.0f) * 0.1f, kMinZoom, kMaxZoom);
        activeZoom_ = val;
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Magnifier) {
            if (!sliderUndoPushed_) {
                doc_.pushUndoSnapshot();
                sliderUndoPushed_ = true;
            }
            doc_.itemsMut()[selectedItem_].zoom = val;
        }
    } else {
        float val = std::clamp(std::round(kMinStrokeW + t * (kMaxStrokeW - kMinStrokeW)), kMinStrokeW, kMaxStrokeW);
        activeStrokeWidth_ = val;
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type != ToolType::Text) {
            if (!sliderUndoPushed_) {
                doc_.pushUndoSnapshot();
                sliderUndoPushed_ = true;
            }
            doc_.itemsMut()[selectedItem_].strokeWidth = val;
        }
    }
}

void OverlayWindow::applyOutlineWidthFromX(float x) {
    float span = outlineSliderTrack_.right - outlineSliderTrack_.left;
    if (span <= 1.0f) return;
    float t = std::clamp((x - outlineSliderTrack_.left) / span, 0.0f, 1.0f);
    float val = std::round(kMinOutlineW + t * (kMaxOutlineW - kMinOutlineW));
    val = std::clamp(val, kMinOutlineW, kMaxOutlineW);

    activeOutlineWidth_ = val;
    if (textEditing_) {
        textOutlineWidth_ = val;
    } else if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
               doc_.items()[selectedItem_].type == ToolType::Text) {
        if (!sliderUndoPushed_) {
            doc_.pushUndoSnapshot();
            sliderUndoPushed_ = true;
        }
        doc_.itemsMut()[selectedItem_].outlineWidth = val;
    }
}

void OverlayWindow::handleButtonClick(ActionId id) {
    // 正在打字时点字体/颜色/粗体/斜体/描边/描边色不中断编辑，直接实时生效！
    const bool isStyleBtn =
        static_cast<int>(id) >= static_cast<int>(ActionId::TextFont);
    if (!isStyleBtn) {
        commitTextEdit(true);
    }

    auto toggleTool = [&](ToolType t) {
        activeTool_ = (activeTool_ == t) ? ToolType::None : t;
        selectedItem_ = -1;
    };
    auto applyToSelectedText = [&](auto&& fn) {
        if (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Text) {
            doc_.pushUndoSnapshot();
            fn(doc_.itemsMut()[selectedItem_]);
        }
    };
    auto applyColorToSelected = [&](uint32_t rgb) {
        if (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size())) {
            auto t = doc_.items()[selectedItem_].type;
            if (t != ToolType::Mosaic && t != ToolType::Blur) {
                doc_.pushUndoSnapshot();
                doc_.itemsMut()[selectedItem_].colorRgb = rgb;
            }
        }
    };

    auto selectSubTool = [&](ToolType t, ToolType& lastSlot) {
        lastSlot = t;
        activeTool_ = t;
        selectedItem_ = -1;
    };

    switch (id) {
    case ActionId::GroupShape:
        if (activeTool_ == ToolType::Rect || activeTool_ == ToolType::Ellipse ||
            activeTool_ == ToolType::Line || activeTool_ == ToolType::Arrow) {
            activeTool_ = ToolType::None;
        } else {
            activeTool_ = lastShapeTool_;
        }
        selectedItem_ = -1;
        break;
    case ActionId::GroupBrush:
        if (activeTool_ == ToolType::Pen || activeTool_ == ToolType::Highlighter) {
            activeTool_ = ToolType::None;
        } else {
            activeTool_ = lastBrushTool_;
        }
        selectedItem_ = -1;
        break;
    case ActionId::GroupMask:
        if (activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur) {
            activeTool_ = ToolType::None;
        } else {
            activeTool_ = lastMaskTool_;
        }
        selectedItem_ = -1;
        break;
    case ActionId::ToolRect:        selectSubTool(ToolType::Rect, lastShapeTool_); break;
    case ActionId::ToolEllipse:     selectSubTool(ToolType::Ellipse, lastShapeTool_); break;
    case ActionId::ToolLine:        selectSubTool(ToolType::Line, lastShapeTool_); break;
    case ActionId::ToolArrow:       selectSubTool(ToolType::Arrow, lastShapeTool_); break;
    case ActionId::ToolPen:         selectSubTool(ToolType::Pen, lastBrushTool_); break;
    case ActionId::ToolHighlighter: selectSubTool(ToolType::Highlighter, lastBrushTool_); break;
    case ActionId::ToolMosaic:      selectSubTool(ToolType::Mosaic, lastMaskTool_); break;
    case ActionId::ToolBlur:        selectSubTool(ToolType::Blur, lastMaskTool_); break;
    case ActionId::MaskBrush:
        maskBrushMode_ = true;
        if (activeTool_ != ToolType::Mosaic && activeTool_ != ToolType::Blur) activeTool_ = lastMaskTool_;
        selectedItem_ = -1;
        break;
    case ActionId::MaskRect:
        maskBrushMode_ = false;
        if (activeTool_ != ToolType::Mosaic && activeTool_ != ToolType::Blur) activeTool_ = lastMaskTool_;
        selectedItem_ = -1;
        break;
    case ActionId::ToolMagnifier:   toggleTool(ToolType::Magnifier); break;
    case ActionId::ToolStep:        toggleTool(ToolType::Step); break;
    case ActionId::ToolText:        toggleTool(ToolType::Text); break;
    case ActionId::Undo:            doc_.undo(); selectedItem_ = -1; break;
    case ActionId::Redo:            doc_.redo(); selectedItem_ = -1; break;
    case ActionId::Ocr:             triggerOcr(); return;
    case ActionId::Translate:       triggerTranslate(); return;
    case ActionId::QrScan:          triggerQrScan(); return;
    case ActionId::ScrollCapture:   finishScrollCapture(); return;
    case ActionId::Pin:             finishPinAndClose(); return;
    case ActionId::Save:            finishSaveAndClose(); return;
    case ActionId::Cancel:          close(); return;
    case ActionId::CopyOk:          finishCopyAndClose(); return;
    case ActionId::TextFont: {
        POINT menuPt{};
        GetCursorPos(&menuPt);
        RECT btnScr{};
        bool hasBtnScr = false;
        for (const auto& b : subButtons_) {
            if (b.id == ActionId::TextFont) {
                btnScr.left   = virtualBounds_.left + static_cast<LONG>(std::lround(b.rect.left));
                btnScr.top    = virtualBounds_.top  + static_cast<LONG>(std::lround(b.rect.top));
                btnScr.right  = virtualBounds_.left + static_cast<LONG>(std::lround(b.rect.right));
                btnScr.bottom = virtualBounds_.top  + static_cast<LONG>(std::lround(b.rect.bottom));
                menuPt.x = btnScr.left;
                menuPt.y = btnScr.bottom + 2;
                hasBtnScr = true;
                break;
            }
        }
        hoverBtnIdx_ = -1;
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
        const bool selIsText = (!textEditing_ && selectedItem_ >= 0 &&
                                selectedItem_ < static_cast<int>(doc_.items().size()) &&
                                doc_.items()[selectedItem_].type == ToolType::Text);
        std::wstring curFam = textEditing_ ? textFontFamily_
                            : (selIsText ? doc_.items()[selectedItem_].fontFamily : activeFontFamily_);
        std::wstring picked;
        bool ok = pickFontFamilyMenu(hwnd_, menuPt, curFam, picked, hasBtnScr ? &btnScr : nullptr);
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        if (ok && !picked.empty()) {
            activeFontFamily_ = picked;
            if (textEditing_) {
                textFontFamily_ = picked;
                updateTextCaret();
            }
            applyToSelectedText([&](Annotation& a) { a.fontFamily = picked; });
        } else if (textEditing_) {
            updateTextCaret();
        }
        break;
    }
    case ActionId::TextBold:
        activeBold_ = !activeBold_;
        if (textEditing_) { textBold_ = !textBold_; activeBold_ = textBold_; updateTextCaret(); }
        applyToSelectedText([&](Annotation& a) { a.bold = !a.bold; activeBold_ = a.bold; });
        break;
    case ActionId::TextItalic:
        activeItalic_ = !activeItalic_;
        if (textEditing_) { textItalic_ = !textItalic_; activeItalic_ = textItalic_; updateTextCaret(); }
        applyToSelectedText([&](Annotation& a) { a.italic = !a.italic; activeItalic_ = a.italic; });
        break;
    case ActionId::TextOutline:
        activeOutline_ = !activeOutline_;
        if (textEditing_) { textOutline_ = !textOutline_; activeOutline_ = textOutline_; }
        applyToSelectedText([&](Annotation& a) { a.outline = !a.outline; activeOutline_ = a.outline; });
        break;
    case ActionId::Color0: case ActionId::Color1: case ActionId::Color2:
    case ActionId::Color3: case ActionId::Color4: case ActionId::Color5:
    case ActionId::Color6: {
        int idx = static_cast<int>(id) - static_cast<int>(ActionId::Color0);
        if (idx >= 0 && idx < 7) {
            activeColor_ = kPalette[idx];
            if (textEditing_) textColor_ = activeColor_;
            applyColorToSelected(activeColor_);
        }
        break;
    }
    case ActionId::CustomColor: {
        uint32_t picked = activeColor_;
        if (pickCustomColor(textEditing_ ? textColor_ : activeColor_, picked)) {
            activeColor_ = picked;
            if (textEditing_) textColor_ = picked;
            applyColorToSelected(picked);
        }
        break;
    }
    case ActionId::OutlineColor0: case ActionId::OutlineColor1: case ActionId::OutlineColor2:
    case ActionId::OutlineColor3: case ActionId::OutlineColor4: case ActionId::OutlineColor5:
    case ActionId::OutlineColor6: {
        int idx = static_cast<int>(id) - static_cast<int>(ActionId::OutlineColor0);
        if (idx >= 0 && idx < 7) {
            activeOutlineColor_ = kOutlinePalette[idx];
            if (textEditing_) textOutlineColor_ = activeOutlineColor_;
            applyToSelectedText([&](Annotation& a) { a.outlineColorRgb = activeOutlineColor_; });
        }
        break;
    }
    case ActionId::OutlineCustomColor: {
        uint32_t picked = activeOutlineColor_;
        if (pickCustomColor(textEditing_ ? textOutlineColor_ : activeOutlineColor_, picked)) {
            activeOutlineColor_ = picked;
            if (textEditing_) textOutlineColor_ = picked;
            applyToSelectedText([&](Annotation& a) { a.outlineColorRgb = picked; });
        }
        break;
    }
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

RECT OverlayWindow::selRectScreen() const {
    return RECT{
        selRect_.left   + virtualBounds_.left,
        selRect_.top    + virtualBounds_.top,
        selRect_.right  + virtualBounds_.left,
        selRect_.bottom + virtualBounds_.top
    };
}

void OverlayWindow::triggerOcr(bool fromFollow) {
    if (!hasSelection_ || rectW(selRect_) < 4 || rectH(selRect_) < 4) return;
    if (!fromFollow && isOcrResultPanelOpen() && !isOcrResultPanelTranslateMode()) {
        closeOcrResultPanel();
        return;
    }
    commitTextEdit(true);
    if (!fromFollow) {
        activeTool_ = ToolType::None;
        selectedItem_ = -1;
    }
    ocrBusy_ = true;
    uint32_t seq = ++ocrSeq_;
    lastOcrSelRect_ = selRect_;

    // 立即按当前选区尺寸/位置贴边展开或随动调整面板（参考 sniplite panel_place）
    placeOcrPanelForRect(hInst_, hwnd_, selRectScreen(), false, tr(StrId::StatusOcrRunning), [this]() {
        if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastOcrCopied));
        close();
    });

    ImageBuffer cropped = doc_.compose(screenImg_, selRect_);
    POINT ptScreen{ selRect_.left + virtualBounds_.left, selRect_.top + virtualBounds_.top };
    float dpi = getDpiScaleForPoint(ptScreen);
    HWND targetHwnd = hwnd_;

    InvalidateRect(hwnd_, nullptr, FALSE);
    std::thread([img = std::move(cropped), dpi, seq, targetHwnd]() mutable {
        auto* res = new OcrResult(OcrClient::instance().recognize(img, dpi));
        if (!PostMessageW(targetHwnd, WM_OCR_DONE, static_cast<WPARAM>(seq), reinterpret_cast<LPARAM>(res))) {
            delete res;
        }
    }).detach();
}

void OverlayWindow::triggerTranslate(bool fromFollow) {
    if (!hasSelection_ || rectW(selRect_) < 4 || rectH(selRect_) < 4) return;
    if (!fromFollow && isOcrResultPanelOpen() && isOcrResultPanelTranslateMode()) {
        closeOcrResultPanel();
        return;
    }
    // 提前校验外置翻译依赖：缺失时直接弹窗提示路径，不浪费时间跑 OCR
    std::wstring transDir, transErr;
    if (!ensurePackReady("translate", transDir, &transErr)) {
        std::wstring hint = transErr.empty() ? getTranslateMissingHint() : transErr;
        showTranslateResultPanel(hInst_, hwnd_, L"en-zh", hint, L"", 0, 0.0, selRectScreen(), false, nullptr);
        if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ErrTransMissing));
        return;
    }
    commitTextEdit(true);
    if (!fromFollow) {
        activeTool_ = ToolType::None;
        selectedItem_ = -1;
    }
    translateBusy_ = true;
    uint32_t seq = ++translateSeq_;
    lastOcrSelRect_ = selRect_;

    placeOcrPanelForRect(hInst_, hwnd_, selRectScreen(), true, tr(StrId::StatusTransRunning), [this]() {
        if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastTransCopied));
        close();
    });

    ImageBuffer cropped = doc_.compose(screenImg_, selRect_);
    POINT ptScreen{ selRect_.left + virtualBounds_.left, selRect_.top + virtualBounds_.top };
    float dpi = getDpiScaleForPoint(ptScreen);
    HWND targetHwnd = hwnd_;
    const wchar_t* errOcrFail    = tr(StrId::ErrOcrFail);
    const wchar_t* errNoTransTxt = tr(StrId::ErrNoTransText);
    const wchar_t* errTransFail  = tr(StrId::ErrTransFail);

    InvalidateRect(hwnd_, nullptr, FALSE);
    std::thread([img = std::move(cropped), dpi, seq, targetHwnd, errOcrFail, errNoTransTxt, errTransFail]() mutable {
        auto* payload = new TranslatePanelPayload();
        OcrResult ocr = OcrClient::instance().recognize(img, dpi);
        if (!ocr.ok) {
            payload->error = ocr.error.empty() ? errOcrFail : ocr.error;
        } else if (ocr.plainText.empty()) {
            payload->error = errNoTransTxt;
        } else {
            // 按 OCR 已完成同行合并的 plainText 拆自然行送翻，避免同一行碎片被拆成多行破坏语义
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
                payload->error = tr.error.empty() ? errTransFail : tr.error;
            } else {
                payload->ok = true;
                payload->direction = tr.direction;
                payload->ocrText = ocr.plainText;
                payload->lineCount = tr.lines.size();
                payload->totalMs = ocr.msFind + ocr.msRead + tr.elapsedMs;
                for (size_t i = 0; i < srcLines.size() && i < tr.lines.size(); ++i) {
                    if (i > 0) {
                        payload->translatedText += L"\r\n";
                        payload->bilingualText += L"\r\n\r\n";
                    }
                    payload->translatedText += tr.lines[i];
                    payload->bilingualText += srcLines[i] + L"\r\n→ " + tr.lines[i];
                }
            }
        }
        if (!PostMessageW(targetHwnd, WM_TRANSLATE_DONE, static_cast<WPARAM>(seq), reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    }).detach();
}

void OverlayWindow::triggerQrScan() {
    if (!hasSelection_ || rectW(selRect_) < 16 || rectH(selRect_) < 16) return;
    commitTextEdit(true);
    ImageBuffer cropped = doc_.compose(screenImg_, selRect_);
    QrScanResult res = scanQrCodes(cropped);
    if (!res.ok) {
        toastText_ = tr(StrId::ToastNoQr);
        toastUntil_ = GetTickCount64() + 1800;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    HWND owner = ownerMsgHwnd_;
    auto notify = cb_.onNotify;
    close();
    presentQrScanResult(owner, res, notify);
}

void OverlayWindow::finishScrollCapture() {
    commitTextEdit(true);
    if (!hasSelection_ || rectW(selRect_) < 32 || rectH(selRect_) < 32) {
        toastText_ = tr(StrId::ToastSelTooSmall);
        toastUntil_ = GetTickCount64() + 1800;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (cb_.onStartScroll) {
        RECT screenRc{
            selRect_.left + virtualBounds_.left,
            selRect_.top + virtualBounds_.top,
            selRect_.right + virtualBounds_.left,
            selRect_.bottom + virtualBounds_.top
        };
        auto scrollFn = cb_.onStartScroll;
        close();
        scrollFn(screenRc);
        return;
    }
    close();
}

void OverlayWindow::finishCopyAndClose() {
    commitTextEdit(true);
    if (hasSelection_ && rectW(selRect_) > 0 && rectH(selRect_) > 0) {
        ImageBuffer out = doc_.compose(screenImg_, selRect_);
        copyImageToClipboard(ownerMsgHwnd_, out);
        auto histFn = cb_.onRecordHistory;
        std::wstring ocrTxt = lastOcrText_;
        std::wstring trTxt = lastTransText_;
        close();
        if (histFn) histFn(out, L"截图", ocrTxt, trTxt);
        return;
    }
    close();
}

void OverlayWindow::finishPinAndClose() {
    commitTextEdit(true);
    if (hasSelection_ && rectW(selRect_) > 0 && rectH(selRect_) > 0 && cb_.onPin) {
        ImageBuffer out = doc_.compose(screenImg_, selRect_);
        POINT screenPos{ selRect_.left + virtualBounds_.left, selRect_.top + virtualBounds_.top };
        auto pinFn = cb_.onPin;
        auto histFn = cb_.onRecordHistory;
        std::wstring ocrTxt = lastOcrText_;
        std::wstring trTxt = lastTransText_;
        close();
        if (histFn) histFn(out, L"截图", ocrTxt, trTxt);
        pinFn(out, screenPos);
        return;
    }
    close();
}

void OverlayWindow::finishSaveAndClose() {
    commitTextEdit(true);
    if (!hasSelection_ || rectW(selRect_) <= 0 || rectH(selRect_) <= 0) {
        close();
        return;
    }
    ImageBuffer out = doc_.compose(screenImg_, selRect_);
    // 先隐藏覆盖窗，避免遮挡系统“另存为”文件框
    ShowWindow(hwnd_, SW_HIDE);
    std::wstring savedPath;
    if (pickSaveImagePath(ownerMsgHwnd_, savedPath)) {
        auto histFn = cb_.onRecordHistory;
        HWND owner = ownerMsgHwnd_;
        std::wstring ocrTxt = lastOcrText_;
        std::wstring trTxt = lastTransText_;
        std::wstring fmtTpl = tr(StrId::ToastSavedFmt);
        // 立刻关闭覆盖层释放界面，将耗时 PNG 编码与写盘移交后台 I/O 线程
        close();

        auto sharedImg = std::make_shared<ImageBuffer>(std::move(out));
        enqueueBackgroundIo([sharedImg, savedPath, owner, fmtTpl]() {
            if (saveImageToFile(savedPath, *sharedImg) && owner) {
                wchar_t nbuf[512]{};
                swprintf_s(nbuf, fmtTpl.c_str(), savedPath.c_str());
                auto* msg = new std::wstring(nbuf);
                if (!PostMessageW(owner, WM_ASYNC_NOTIFY, 0, reinterpret_cast<LPARAM>(msg))) {
                    delete msg;
                }
            }
        });
        if (histFn) histFn(*sharedImg, L"截图", ocrTxt, trTxt);
    } else {
        // 用户点取消：恢复覆盖层继续编辑
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

LRESULT CALLBACK OverlayWindow::wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    OverlayWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        self = static_cast<OverlayWindow*>(cs->lpCreateParams);
        if (self) self->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<OverlayWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    }
    if (self) return self->handleMessage(hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT OverlayWindow::handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        if (open_ && !screenImg_.empty()) {
            render();
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_SETCURSOR: {
        if (LOWORD(lp) != HTCLIENT) break;
        POINT pt = lastMousePt_;
        float dpi = getDpiScaleForPoint(POINT{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top });
        if (draggingSlider_ != ActiveSlider::None ||
            (hasSelection_ && (hitTestToolbar(pt) ||
                               (subSliderHit_.right > subSliderHit_.left && pointInRectF(pt, subSliderHit_)) ||
                               (outlineSliderHit_.right > outlineSliderHit_.left && pointInRectF(pt, outlineSliderHit_))))) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        if (hasSelection_ && activeTool_ == ToolType::None) {
            int h = hitTestResizeHandle(pt, dpi);
            if (h == 0 || h == 4) { SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE)); return TRUE; }
            if (h == 2 || h == 6) { SetCursor(LoadCursorW(nullptr, IDC_SIZENESW)); return TRUE; }
            if (h == 1 || h == 5) { SetCursor(LoadCursorW(nullptr, IDC_SIZENS));   return TRUE; }
            if (h == 3 || h == 7) { SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));   return TRUE; }
            if (PtInRect(&selRect_, pt)) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return TRUE;
            }
        }
        if (textEditing_) {
            D2D1_RECT_F tb{};
            D2D1_POINT_2F tc{};
            float tlh = 0.0f;
            measureActiveText(tb, tc, tlh);
            D2D1_RECT_F outer = D2D1::RectF(tb.left - 8.0f * dpi, tb.top - 6.0f * dpi,
                                            tb.right + 10.0f * dpi, tb.bottom + 6.0f * dpi);
            if (std::hypot(pt.x - outer.right, pt.y - outer.bottom) <= 10.0f * dpi) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                return TRUE;
            }
            if (pointInRectF(pt, tb)) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            if (pointInRectF(pt, outer)) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return TRUE;
            }
        }
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Text) {
            auto b = doc_.boundsOf(doc_.items()[selectedItem_]);
            if (std::hypot(pt.x - (b.right + 4.0f), pt.y - (b.bottom + 4.0f)) <= 10.0f * dpi) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                return TRUE;
            }
        }
        if (hasSelection_ && !textEditing_ && hoverItem_ >= 0) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
            return TRUE;
        }
        if (hasSelection_ && activeTool_ == ToolType::Text && PtInRect(&selRect_, pt)) {
            SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            return TRUE;
        }
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return TRUE;
    }

    case WM_TIMER:
        if (wp == kTimerCaret && textEditing_) {
            caretVisible_ = !caretVisible_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        break;

    case WM_MOUSEWHEEL:
        if (textEditing_) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            textFontSize_ = std::clamp(textFontSize_ + (delta > 0 ? 2.0f : -2.0f), 12.0f, 120.0f);
            updateTextCaret();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (hasSelection_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Text) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            auto& a = doc_.itemsMut()[selectedItem_];
            a.fontSize = std::clamp(a.fontSize + (delta > 0 ? 2.0f : -2.0f), 12.0f, 120.0f);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        break;

    case WM_IME_STARTCOMPOSITION:
        if (textEditing_) {
            updateTextCaret();
        }
        return DefWindowProcW(hwnd, msg, wp, lp);

    case WM_IME_COMPOSITION:
        if (textEditing_) {
            if (lp & GCS_COMPSTR) {
                if (HIMC himc = ImmGetContext(hwnd)) {
                    LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                    if (bytes > 0) {
                        imeCompStr_.resize(static_cast<size_t>(bytes) / sizeof(wchar_t));
                        ImmGetCompositionStringW(himc, GCS_COMPSTR, imeCompStr_.data(), static_cast<DWORD>(bytes));
                    } else {
                        imeCompStr_.clear();
                    }
                    ImmReleaseContext(hwnd, himc);
                }
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            if (lp & GCS_RESULTSTR) {
                imeCompStr_.clear();
                // 放行给 DefWindowProcW，由 Windows 自动拆解为 WM_CHAR 写入正文
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);

    case WM_IME_ENDCOMPOSITION:
        if (textEditing_) {
            imeCompStr_.clear();
            updateTextCaret();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);

    case WM_CHAR:
        if (textEditing_) {
            wchar_t ch = static_cast<wchar_t>(wp);
            if (ch == L'\b') {
                if (!deleteActiveTextSelection() && textCaret_ > 0 && !textBuf_.empty()) {
                    size_t delEnd = std::min(textCaret_, textBuf_.size());
                    size_t delStart = delEnd - 1;
                    // 兼容 UTF-16 代理对（如 emoji）完整退格
                    if (delStart > 0 && textBuf_[delStart] >= 0xDC00 && textBuf_[delStart] <= 0xDFFF &&
                        textBuf_[delStart - 1] >= 0xD800 && textBuf_[delStart - 1] <= 0xDBFF) {
                        --delStart;
                    }
                    textBuf_.erase(delStart, delEnd - delStart);
                    textCaret_ = textAnchor_ = delStart;
                }
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ch == L'\n') {
                // Ctrl+Enter 确认完成（与 sniplite 一致）
                commitTextEdit(true);
            } else if (ch == L'\r') {
                insertActiveText(L"\n");
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ch >= 0x20 || ch == L'\t') {
                insertActiveText(std::wstring(1, ch));
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }
        break;

    case WM_OCR_DONE: {
        auto* res = reinterpret_cast<OcrResult*>(lp);
        if (!res) return 0;
        if (static_cast<uint32_t>(wp) != ocrSeq_) {
            delete res;
            return 0;
        }
        ocrBusy_ = false;
        OcrResult result = std::move(*res);
        delete res;

        // 若用户在识别途中主动关闭了面板，则不再重新弹出（参考 sniplite job_done）
        if (isOcrResultPanelOpen() && !isOcrResultPanelTranslateMode()) {
            if (result.ok && !result.plainText.empty()) {
                lastOcrText_ = result.plainText;
            }
            showOcrResultPanel(hInst_, hwnd_, result, selRectScreen(), false, [this]() {
                if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastOcrCopied));
                close();
            });
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }

    case WM_TRANSLATE_DONE: {
        auto* p = reinterpret_cast<TranslatePanelPayload*>(lp);
        if (!p) return 0;
        if (static_cast<uint32_t>(wp) != translateSeq_) {
            delete p;
            return 0;
        }
        translateBusy_ = false;
        if (isOcrResultPanelOpen() && isOcrResultPanelTranslateMode()) {
            if (!p->ok) {
                showTranslateResultPanel(hInst_, hwnd_, L"en-zh",
                                         p->error.empty() ? tr(StrId::ErrTransFail) : p->error, L"",
                                         0, 0.0, selRectScreen(), false, nullptr);
            } else {
                if (!p->ocrText.empty()) lastOcrText_ = p->ocrText;
                lastTransText_ = p->translatedText;
                showTranslateResultPanel(hInst_, hwnd_, p->direction, p->translatedText, p->bilingualText,
                                         p->lineCount, p->totalMs, selRectScreen(), false, [this]() {
                    if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastTransCopied));
                    close();
                });
            }
        }
        delete p;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        lastMousePt_ = pt;

        // 先检查工具栏与粗细/字号/描边拖动条（打字时操作样式不打断输入）
        if (hasSelection_) {
            if (subSliderHit_.right > subSliderHit_.left && pointInRectF(pt, subSliderHit_)) {
                draggingSlider_ = ActiveSlider::SubSize;
                sliderUndoPushed_ = false;
                applySubSliderFromX(static_cast<float>(pt.x));
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (outlineSliderHit_.right > outlineSliderHit_.left && pointInRectF(pt, outlineSliderHit_)) {
                draggingSlider_ = ActiveSlider::OutlineWidth;
                sliderUndoPushed_ = false;
                applyOutlineWidthFromX(static_cast<float>(pt.x));
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (const auto* btn = hitTestToolbar(pt)) {
                handleButtonClick(btn->id);
                return 0;
            }
            // 点击工具栏/属性栏/描边栏内部空白或数值文字处不穿透到画布，也不打断打字
            if (pointInRectF(pt, mainBarRect_) ||
                (subBarRect_.right > subBarRect_.left && pointInRectF(pt, subBarRect_)) ||
                (outlineBarRect_.right > outlineBarRect_.left && pointInRectF(pt, outlineBarRect_))) {
                return 0;
            }
        }

        // 正在打字时：
        // - 点右下角缩放手柄 -> 拖拽拉大拉小字号！
        // - 点在文字内容内 -> 定位光标并支持鼠标拖动选中文字！
        // - 点在虚线边框边缘 -> 直接拖动移动当前编辑中的文字框！
        // - 点在框外 -> 提交当前文字
        if (textEditing_) {
            float dpi = getDpiScaleForPoint(POINT{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top });
            D2D1_RECT_F tb{};
            D2D1_POINT_2F tc{};
            float tlh = 0.0f;
            measureActiveText(tb, tc, tlh);
            D2D1_RECT_F outer = D2D1::RectF(tb.left - 8.0f * dpi, tb.top - 6.0f * dpi,
                                            tb.right + 10.0f * dpi, tb.bottom + 6.0f * dpi);
            if (std::hypot(pt.x - outer.right, pt.y - outer.bottom) <= 10.0f * dpi) {
                textResizingBox_ = true;
                resizeStartFontSize_ = textFontSize_;
                resizeStartBaseH_ = std::max(16.0f, outer.bottom - textPos_.y);
                SetCapture(hwnd_);
                return 0;
            }
            if (pointInRectF(pt, tb)) {
                size_t pos = hitTestActiveTextPos(pt);
                textCaret_ = pos;
                if (!(GetKeyState(VK_SHIFT) & 0x8000)) {
                    textAnchor_ = pos;
                }
                textSelecting_ = true;
                SetCapture(hwnd_);
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (pointInRectF(pt, outer)) {
                textMovingBox_ = true;
                SetCapture(hwnd_);
                return 0;
            }

            bool wasBlank = true;
            for (wchar_t ch : textBuf_) {
                if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') { wasBlank = false; break; }
            }
            commitTextEdit(true);
            if (activeTool_ == ToolType::Text && PtInRect(&selRect_, pt) && wasBlank) {
                beginTextEdit(pt, -1);
            }
            return 0;
        }

        float dpi = getDpiScaleForPoint(POINT{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top });
        dragStartPt_ = pt;

        if (!hasSelection_) {
            dragMode_ = DragMode::NewSelection;
            selRect_ = RECT{ pt.x, pt.y, pt.x, pt.y };
            SetCapture(hwnd_);
            return 0;
        }

        int h = hitTestResizeHandle(pt, dpi);
        if (h >= 0 && activeTool_ == ToolType::None) {
            dragMode_ = DragMode::ResizeSelection;
            resizeHandle_ = h;
            dragStartSel_ = selRect_;
            SetCapture(hwnd_);
            return 0;
        }

        // 检测是否点中已选中文字标注的右下角缩放手柄（拉大拉小字号）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Text) {
            const auto& a = doc_.items()[selectedItem_];
            auto b = doc_.boundsOf(a);
            if (std::hypot(pt.x - (b.right + 4.0f), pt.y - (b.bottom + 4.0f)) <= 10.0f * dpi) {
                resizeStartFontSize_ = a.fontSize;
                resizeStartBaseH_ = std::max(16.0f, (b.bottom + 4.0f) - a.start.y);
                movedAnnotation_ = false;
                dragMode_ = DragMode::ResizeTextAnnotation;
                SetCapture(hwnd_);
                return 0;
            }
        }

        // 优先检测是否点中已有标注图元（涂抹打码模式下直接继续补涂不抢选旧马赛克，右键退回指针即可随时拖动/删除）
        const bool paintingMaskNow = (activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur) && maskBrushMode_;
        if (!paintingMaskNow && PtInRect(&selRect_, pt)) {
            int hit = doc_.hitTest(D2D1::Point2F((float)pt.x, (float)pt.y));
            if (hit >= 0) {
                selectedItem_ = hit;
                movedAnnotation_ = false;
                dragMode_ = DragMode::MoveAnnotation;
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }

        // 未命中已有图元时，执行当前标注工具的新建绘制
        if (activeTool_ != ToolType::None && PtInRect(&selRect_, pt)) {
            if (activeTool_ == ToolType::Text) {
                beginTextEdit(pt, -1);
                return 0;
            }
            if (activeTool_ == ToolType::Step) {
                doc_.pushUndoSnapshot();
                Annotation a;
                a.type = ToolType::Step;
                a.colorRgb = activeColor_;
                a.strokeWidth = activeStrokeWidth_;
                a.stepNumber = doc_.nextStepNumber();
                a.start = D2D1::Point2F((float)pt.x, (float)pt.y);
                a.end = a.start;
                selectedItem_ = doc_.add(std::move(a));
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            dragMode_ = DragMode::DrawAnnotation;
            draftItem_ = Annotation{};
            draftItem_.type = activeTool_;
            draftItem_.colorRgb = activeColor_;
            draftItem_.strokeWidth = activeStrokeWidth_;
            draftItem_.zoom = activeZoom_;
            draftItem_.start = D2D1::Point2F((float)pt.x, (float)pt.y);
            draftItem_.end = draftItem_.start;
            if (activeTool_ == ToolType::Pen || activeTool_ == ToolType::Highlighter ||
                ((activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur) && maskBrushMode_)) {
                draftItem_.points.push_back(draftItem_.start);
            }
            hasDraft_ = true;
            selectedItem_ = -1;
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        if (h >= 0) {
            dragMode_ = DragMode::ResizeSelection;
            resizeHandle_ = h;
            dragStartSel_ = selRect_;
            SetCapture(hwnd_);
            return 0;
        }

        if (PtInRect(&selRect_, pt)) {
            selectedItem_ = -1;
            dragMode_ = DragMode::MoveSelection;
            dragStartSel_ = selRect_;
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        int dx = pt.x - lastMousePt_.x;
        int dy = pt.y - lastMousePt_.y;
        lastMousePt_ = pt;

        if (draggingSlider_ == ActiveSlider::SubSize) {
            applySubSliderFromX(static_cast<float>(pt.x));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (draggingSlider_ == ActiveSlider::OutlineWidth) {
            applyOutlineWidthFromX(static_cast<float>(pt.x));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (textResizingBox_ && textEditing_) {
            float curH = std::max(12.0f, static_cast<float>(pt.y) - textPos_.y);
            textFontSize_ = std::clamp(resizeStartFontSize_ * (curH / resizeStartBaseH_), 12.0f, 120.0f);
            updateTextCaret();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (textSelecting_ && textEditing_) {
            textCaret_ = hitTestActiveTextPos(pt);
            updateTextCaret();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (textMovingBox_ && textEditing_) {
            textPos_.x += static_cast<float>(dx);
            textPos_.y += static_cast<float>(dy);
            updateTextCaret();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        if (dragMode_ == DragMode::NewSelection) {
            if (std::abs(pt.x - dragStartPt_.x) > 3 || std::abs(pt.y - dragStartPt_.y) > 3) {
                hasSelection_ = true;
                selRect_ = normalizeRect(dragStartPt_.x, dragStartPt_.y, pt.x, pt.y);
                clampSelection();
            }
        } else if (dragMode_ == DragMode::MoveSelection) {
            int w = rectW(dragStartSel_), h = rectH(dragStartSel_);
            int nx = std::clamp<int>(dragStartSel_.left + (pt.x - dragStartPt_.x), 0, screenImg_.width - w);
            int ny = std::clamp<int>(dragStartSel_.top + (pt.y - dragStartPt_.y), 0, screenImg_.height - h);
            selRect_ = RECT{ nx, ny, nx + w, ny + h };
            if (isOcrResultPanelOpen()) ocrPanelSyncPending_ = true;
        } else if (dragMode_ == DragMode::ResizeSelection) {
            RECT r = dragStartSel_;
            int ox = pt.x - dragStartPt_.x;
            int oy = pt.y - dragStartPt_.y;
            if (resizeHandle_ == 0 || resizeHandle_ == 6 || resizeHandle_ == 7) r.left += ox;
            if (resizeHandle_ == 2 || resizeHandle_ == 3 || resizeHandle_ == 4) r.right += ox;
            if (resizeHandle_ == 0 || resizeHandle_ == 1 || resizeHandle_ == 2) r.top += oy;
            if (resizeHandle_ == 4 || resizeHandle_ == 5 || resizeHandle_ == 6) r.bottom += oy;
            selRect_ = normalizeRect(r.left, r.top, r.right, r.bottom);
            clampSelection();
            if (isOcrResultPanelOpen()) ocrPanelSyncPending_ = true;
        } else if (dragMode_ == DragMode::DrawAnnotation && hasDraft_) {
            float ex = static_cast<float>(pt.x);
            float ey = static_cast<float>(pt.y);
            // 按住 Shift 锁定正方形/正圆，或锁定直线/箭头为 0°/45°/90° 方向
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                float ddx = ex - draftItem_.start.x;
                float ddy = ey - draftItem_.start.y;
                if (draftItem_.type == ToolType::Rect || draftItem_.type == ToolType::Ellipse) {
                    float side = std::max(std::abs(ddx), std::abs(ddy));
                    ex = draftItem_.start.x + (ddx >= 0 ? side : -side);
                    ey = draftItem_.start.y + (ddy >= 0 ? side : -side);
                } else if (draftItem_.type == ToolType::Line || draftItem_.type == ToolType::Arrow) {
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
            if (draftItem_.type == ToolType::Pen || draftItem_.type == ToolType::Highlighter ||
                ((draftItem_.type == ToolType::Mosaic || draftItem_.type == ToolType::Blur) && !draftItem_.points.empty())) {
                if (draftItem_.points.empty() ||
                    std::hypot(ex - draftItem_.points.back().x, ey - draftItem_.points.back().y) >= 2.0f) {
                    draftItem_.points.push_back(draftItem_.end);
                }
            }
        } else if (dragMode_ == DragMode::ResizeTextAnnotation && selectedItem_ >= 0 &&
                   selectedItem_ < static_cast<int>(doc_.items().size())) {
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
            float curH = std::max(12.0f, static_cast<float>(pt.y) - a.start.y);
            a.fontSize = std::clamp(resizeStartFontSize_ * (curH / resizeStartBaseH_), 12.0f, 120.0f);
        } else if (dragMode_ == DragMode::MoveAnnotation && selectedItem_ >= 0) {
            if ((dx != 0 || dy != 0)) {
                if (!movedAnnotation_) {
                    doc_.pushUndoSnapshot();
                    movedAnnotation_ = true;
                }
                doc_.moveAt(selectedItem_, static_cast<float>(dx), static_cast<float>(dy));
            }
        } else if (!hasSelection_) {
            updateHoverWindow(pt);
        } else {
            // 更新工具栏按钮 Hover 态（主栏 / 属性栏 / 描边栏）
            hoverBtnIdx_ = -1;
            hoverBarIdx_ = 0;
            for (size_t i = 0; i < mainButtons_.size(); ++i) {
                if (pointInRectF(pt, mainButtons_[i].rect)) { hoverBtnIdx_ = (int)i; hoverBarIdx_ = 0; break; }
            }
            if (hoverBtnIdx_ < 0) {
                for (size_t i = 0; i < subButtons_.size(); ++i) {
                    if (pointInRectF(pt, subButtons_[i].rect)) {
                        hoverBtnIdx_ = (int)i; hoverBarIdx_ = 1; break;
                    }
                }
            }
            if (hoverBtnIdx_ < 0) {
                for (size_t i = 0; i < outlineButtons_.size(); ++i) {
                    if (pointInRectF(pt, outlineButtons_[i].rect)) {
                        hoverBtnIdx_ = (int)i; hoverBarIdx_ = 2; break;
                    }
                }
            }
            hoverSlider_ = ActiveSlider::None;
            if (hoverBtnIdx_ < 0) {
                if (subSliderHit_.right > subSliderHit_.left && pointInRectF(pt, subSliderHit_)) {
                    hoverSlider_ = ActiveSlider::SubSize;
                } else if (outlineSliderHit_.right > outlineSliderHit_.left && pointInRectF(pt, outlineSliderHit_)) {
                    hoverSlider_ = ActiveSlider::OutlineWidth;
                }
            }
            // 更新已有标注图元的悬停命中态（涂抹打码时不触发移动光标，保持专心连续涂抹）
            const bool paintingMask = (activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur) && maskBrushMode_;
            if (!paintingMask && hoverBtnIdx_ < 0 && hoverSlider_ == ActiveSlider::None && !textEditing_ && PtInRect(&selRect_, pt)) {
                hoverItem_ = doc_.hitTest(D2D1::Point2F((float)pt.x, (float)pt.y));
            } else {
                hoverItem_ = -1;
            }
        }

        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (draggingSlider_ != ActiveSlider::None) {
            draggingSlider_ = ActiveSlider::None;
            sliderUndoPushed_ = false;
            ReleaseCapture();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (textSelecting_ || textMovingBox_ || textResizingBox_) {
            textSelecting_ = false;
            textMovingBox_ = false;
            textResizingBox_ = false;
            ReleaseCapture();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (dragMode_ == DragMode::NewSelection) {
            if (!hasSelection_ && hasHoverWin_) {
                selRect_ = hoverWinRect_;
                hasSelection_ = true;
            }
        } else if (dragMode_ == DragMode::DrawAnnotation && hasDraft_) {
            float span = std::hypot(draftItem_.end.x - draftItem_.start.x, draftItem_.end.y - draftItem_.start.y);
            if (draftItem_.type == ToolType::Magnifier && span < 8.0f) {
                const float defR = 56.0f;
                D2D1_POINT_2F c = draftItem_.start;
                draftItem_.start = D2D1::Point2F(c.x - defR, c.y - defR);
                draftItem_.end   = D2D1::Point2F(c.x + defR, c.y + defR);
                span = defR * 2.0f;
            }
            bool isMaskBrushDraft = (draftItem_.type == ToolType::Mosaic || draftItem_.type == ToolType::Blur) &&
                                    !draftItem_.points.empty();
            if (span >= 3.0f || draftItem_.points.size() >= 2 || isMaskBrushDraft) {
                doc_.pushUndoSnapshot();
                selectedItem_ = doc_.add(std::move(draftItem_));
            }
            hasDraft_ = false;
        }
        const DragMode finishedMode = dragMode_;
        if (dragMode_ != DragMode::None) {
            dragMode_ = DragMode::None;
            resizeHandle_ = -1;
            ReleaseCapture();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        // 参照 sniplite ocr_follow()：选区移动或缩放结束后，先精准贴齐面板最终位置与高度，若选区变化则自动重识别
        if ((finishedMode == DragMode::MoveSelection || finishedMode == DragMode::ResizeSelection) &&
            hasSelection_ && isOcrResultPanelOpen()) {
            ocrPanelSyncPending_ = false;
            repositionOcrResultPanel(selRectScreen(), false);
            if (!EqualRect(&selRect_, &lastOcrSelRect_)) {
                if (isOcrResultPanelTranslateMode()) triggerTranslate(true);
                else triggerOcr(true);
            }
        }
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (hasSelection_ && PtInRect(&selRect_, pt)) {
            int hit = doc_.hitTest(D2D1::Point2F((float)pt.x, (float)pt.y));
            if (hit >= 0 && doc_.items()[hit].type == ToolType::Text) {
                beginTextEdit(pt, hit);
                return 0;
            }
            if (activeTool_ == ToolType::None) {
                finishCopyAndClose();
                return 0;
            }
        }
        return 0;
    }

    case WM_RBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (textEditing_) {
            commitTextEdit(true);
            return 0;
        }
        if (hasSelection_ && PtInRect(&selRect_, pt)) {
            if (activeTool_ != ToolType::None) {
                activeTool_ = ToolType::None;
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else {
                // 选区内部右键退回重新框选，同步收起 OCR/翻译面板
                closeOcrResultPanel();
                hasSelection_ = false;
                doc_.clear();
                selectedItem_ = -1;
                updateHoverWindow(pt);
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        } else {
            // 选区外部空白处右键或尚未框选时右键：直接退出截图模式
            close();
        }
        return 0;
    }

    case WM_KEYDOWN: {
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;

        if (wp == VK_ESCAPE) {
            if (textEditing_) { commitTextEdit(true); return 0; }
            close();
            return 0;
        }
        if (textEditing_) {
            if (ctrl && wp == VK_RETURN) { commitTextEdit(true); return 0; }
            if (ctrl && wp == 'A') {
                textAnchor_ = 0;
                textCaret_ = textBuf_.size();
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (ctrl && (wp == 'C' || wp == 'X')) {
                size_t a = std::min(textAnchor_, textCaret_);
                size_t b = std::max(textAnchor_, textCaret_);
                if (b > a && b <= textBuf_.size()) {
                    copyTextToClipboard(hwnd, textBuf_.substr(a, b - a));
                    if (wp == 'X') {
                        deleteActiveTextSelection();
                        updateTextCaret();
                        InvalidateRect(hwnd_, nullptr, FALSE);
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
                            updateTextCaret();
                            InvalidateRect(hwnd_, nullptr, FALSE);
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
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_RIGHT) {
                if (!shift && textAnchor_ != textCaret_) {
                    textCaret_ = textAnchor_ = std::max(textAnchor_, textCaret_);
                } else if (textCaret_ < textBuf_.size()) {
                    if (textBuf_[textCaret_] >= 0xD800 && textBuf_[textCaret_] <= 0xDBFF && textCaret_ + 1 < textBuf_.size()) {
                        textCaret_ += 2;
                    } else {
                        ++textCaret_;
                    }
                    if (!shift) textAnchor_ = textCaret_;
                }
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_HOME) {
                textCaret_ = 0;
                if (!shift) textAnchor_ = textCaret_;
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_END) {
                textCaret_ = textBuf_.size();
                if (!shift) textAnchor_ = textCaret_;
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_DELETE) {
                if (!deleteActiveTextSelection() && textCaret_ < textBuf_.size()) {
                    size_t delLen = (textBuf_[textCaret_] >= 0xD800 && textBuf_[textCaret_] <= 0xDBFF &&
                                     textCaret_ + 1 < textBuf_.size()) ? 2 : 1;
                    textBuf_.erase(textCaret_, delLen);
                }
                updateTextCaret();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            return 0;
        }
        // 取色放大镜显示期间：按 Shift 一键切换 HEX / RGB 格式，按 C 复制当前格式色值
        const bool magVisible = !hasSelection_ || dragMode_ == DragMode::NewSelection || dragMode_ == DragMode::ResizeSelection;
        if (magVisible && wp == VK_SHIFT && ((lp & 0x40000000) == 0)) {
            colorPickerRgb_ = !colorPickerRgb_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (magVisible && wp == 'C' && !ctrl) {
            uint32_t px = screenImg_.pixelAt(lastMousePt_.x, lastMousePt_.y);
            int b = px & 0xFF, g = (px >> 8) & 0xFF, r = (px >> 16) & 0xFF;
            wchar_t buf[64]{};
            if (colorPickerRgb_) swprintf_s(buf, L"rgb(%d, %d, %d)", r, g, b);
            else                 swprintf_s(buf, L"#%02X%02X%02X", r, g, b);
            copyTextToClipboard(hwnd_, buf);
            wchar_t tbuf[96]{};
            swprintf_s(tbuf, tr(StrId::ToastCopiedFmt), buf);
            toastText_ = tbuf;
            toastUntil_ = GetTickCount64() + 1400;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (hasSelection_) {
            if (wp == VK_RETURN) { finishCopyAndClose(); return 0; }
            if (ctrl && wp == 'Z') { doc_.undo(); selectedItem_ = -1; InvalidateRect(hwnd_, nullptr, FALSE); return 0; }
            if ((wp == VK_DELETE || wp == VK_BACK) && selectedItem_ >= 0) {
                doc_.removeAt(selectedItem_);
                selectedItem_ = -1;
                hoverItem_ = -1;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        return 0;
    }

    case WM_DESTROY:
        open_ = false;
        discardRenderTarget();
        hwnd_ = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace yg
