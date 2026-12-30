#include "overlay.h"
#include "dxgi_capture.h"
#include "lang.h"
#include "settings.h"
#include "overlay_pack.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include "translate_worker.h"
#include "translate_online.h"
#include "qr_scanner.h"
#include <imm.h>
#include <thread>

namespace yg {

namespace {

constexpr UINT WM_OCR_DONE       = WM_APP + 201;
constexpr UINT WM_TRANSLATE_DONE = WM_APP + 202;
constexpr UINT WM_SMART_HIT      = WM_APP + 203;

struct TranslatePanelPayload {
    bool ok = false;
    std::wstring error;
    std::wstring direction;
    std::wstring ocrText;
    std::wstring translatedText;
    std::wstring bilingualText;
    std::wstring translatedTableText;
    size_t lineCount = 0;
    double totalMs = 0.0;
    OcrResult ocr;
    std::vector<std::wstring> translatedParagraphs;
};
constexpr UINT_PTR kTimerCaret = 1;
constexpr UINT_PTR kTimerHoverAnim = 2;
constexpr UINT_PTR kTimerRepaint = 4;
// 参考 snow-shot screenshotsmartselectiontransition：Soft 档 101ms、Fast 档 67ms，
// 默认用 Soft；时间驱动 ease-out，落位容差 0.4px
constexpr int   kHoverAnimMs = 101;
constexpr float kHoverSnapTolerance = 0.4f;
constexpr ULONGLONG kRepaintMinIntervalMs = 16;

inline bool rectEq1px(const RECT& a, const RECT& b) {
    return std::abs(a.left - b.left) <= 1 && std::abs(a.top - b.top) <= 1 &&
           std::abs(a.right - b.right) <= 1 && std::abs(a.bottom - b.bottom) <= 1;
}

// 选中已有图元时，把当前工具与「记住的子工具」同步到该图元类型：
// 工具条图标、二级工具条、点空白处新建的默认行为三者都对应选中图元。
inline void adoptSelectedTool(ToolType t, ToolType& active,
                              ToolType& lastShape, ToolType& lastBrush, ToolType& lastMask) {
    active = t;
    if (t == ToolType::Rect || t == ToolType::Ellipse || t == ToolType::Triangle ||
        t == ToolType::Line || t == ToolType::Arrow || t == ToolType::Distance ||
        t == ToolType::Angle) lastShape = t;
    else if (t == ToolType::Pen || t == ToolType::Highlighter) lastBrush = t;
    else if (t == ToolType::Mosaic || t == ToolType::Blur || t == ToolType::SmartErase) lastMask = t;
}

// 可旋转标注（文字 / 矩形 / 椭圆）的局部手柄矩形：文字取文本实际尺寸，形状取起终点外接框，再统一外扩 pad
inline D2D1_RECT_F rotatableLocalRect(const Annotation& a, float pad) {
    if (a.type == ToolType::Text) {
        const auto sz = AnnotationDocument::textBoundsFor(a.text, a.fontSize, a.bold, a.italic, a.fontFamily);
        return D2D1::RectF(a.start.x - pad, a.start.y - pad,
                           a.start.x + sz.width + pad, a.start.y + sz.height + pad);
    }
    return expandRectF(makeNormRectF(a.start, a.end), pad);
}

// 两条层级链是否完全相同（≤1px），用于判断"保留用户手选层级"还是"回最细一级"
inline bool chainsEqual1px(const std::vector<RECT>& a, const std::vector<RECT>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (!rectEq1px(a[i], b[i])) return false;
    }
    return true;
}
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
constexpr float kMaxStrokeW      = 40.0f;
constexpr float kMaxMaskStrength = 20.0f; // 遮挡强度绘制端 w≈20 饱和，滑块/滚轮上限封到 20
// 字号 range 与放大镜倍率 range 统一放 annotation.h（截图侧与画布侧共用）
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
    // 只排除自己的遮罩窗口：设置窗口/预览窗口这类正常窗口必须能被框住
    windows_ = enumerateTopWindows(virtualBounds_, { hwnd_ });

    // 重置会话状态
    hasSelection_ = false;
    selRect_ = {};
    selRegion_.clear();
    clearMergedState();
    addingRegion_ = false;
    hasAddPreview_ = false;
    addPreviewRect_ = {};
    selectedRegionIdx_ = -1;
    hoverRegionIdx_ = -1;
    dragStartRegions_.clear();
    movingAllRegions_ = false;
    hasHoverWin_ = false;
    hoverChain_.clear();
    hoverChainIdx_ = 0;
    animHoverRect_ = {};
    animFromRect_ = {};
    animStartTick_ = 0;
    hasAnimHover_ = false;
    lastRepaintTick_ = 0;
    repaintPending_ = false;
    dragMode_ = DragMode::None;
    resizeHandle_ = -1;
    doc_.clear();
    activeTool_ = ToolType::None;
    hasDraft_ = false;
    selectedItem_ = -1;
    hoverItem_ = -1;
    pendingSelectIdx_ = -1;
    movedAnnotation_ = false;
    lastClickAddedItem_ = false;
    lastClickStartedEmptyText_ = false;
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
    ocrOverlay_.clear();
    lastOcrCrop_.reset();
    ocrOverlayReqMode_ = false;
    transOverlayReqMode_ = false;
    ocrOverlayDragging_ = false;
    lastTransDir_.clear();
    lastTransBilingual_.clear();
    lastTransTable_.clear();
    lastTransLineCount_ = 0;
    lastTransMs_ = 0.0;
    origPreviewVisible_ = false;
    origPreviewCustomPos_ = false;
    origPreviewDragging_ = false;
    origPreviewCardRect_ = {};
    origPreviewImgRect_ = {};
    origPreviewCloseRect_ = {};
    origPreviewCloseHover_ = false;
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

    // 按设置决定是否启动后台三层智能选区会话（默认关闭，仅走轻量顶层窗口吸附）
    smartSelectEnabled_ = getActiveAppSettings().smartSelection;
    if (smartSelectEnabled_) {
        smartSelector_.beginSession(virtualBounds_, windows_, hwnd_, WM_SMART_HIT);
    }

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
    if (smartSelectEnabled_) {
        smartSelector_.endSession();
        smartSelectEnabled_ = false;
    }
    closeOcrResultPanel();
    commitTextEdit(false);
    commitDistEdit(false);
    commitWmTextEdit(false);
    angleWaitingSecondArm_ = false;
    angleDragHandle_ = -1;
    distDragHandle_ = -1;
    cornerDragIdx_ = -1;
    triAnchorIdx_ = -1;
    triSegIdx_ = -1;
    triSegPendingAdd_ = false;
    hasDraft_ = false;
    // 保留 hwnd_ 与轻量 ID2D1HwndRenderTarget 以实现下次秒开，仅释放大图位图与会话内存
    screenBmp_.Reset();
    if (hwnd_) {
        if (GetCapture() == hwnd_) ReleaseCapture();
        KillTimer(hwnd_, kTimerCaret);
        KillTimer(hwnd_, kTimerHoverAnim);
        KillTimer(hwnd_, kTimerRepaint);
        repaintPending_ = false;
        if (savedImc_) {
            ImmAssociateContext(hwnd_, savedImc_);
            savedImc_ = nullptr;
        }
        ShowWindow(hwnd_, SW_HIDE);
    }
    screenImg_.reset();
    DxgiCapturer::instance().clearFrameCache();
    selRegion_.clear();
    clearMergedState();
    addingRegion_ = false;
    hasAddPreview_ = false;
    addPreviewRect_ = {};
    selectedRegionIdx_ = -1;
    hoverRegionIdx_ = -1;
    dragStartRegions_.clear();
    movingAllRegions_ = false;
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
    ocrOverlay_.clear();
    lastOcrCrop_.reset();
    ocrOverlayReqMode_ = false;
    transOverlayReqMode_ = false;
    ocrOverlayDragging_ = false;
    lastTransDir_.clear();
    lastTransBilingual_.clear();
    lastTransTable_.clear();
    lastTransLineCount_ = 0;
    lastTransMs_ = 0.0;
    origPreviewVisible_ = false;
    origPreviewCustomPos_ = false;
    origPreviewDragging_ = false;
    origPreviewCardRect_ = {};
    origPreviewImgRect_ = {};
    origPreviewCloseRect_ = {};
    origPreviewCloseHover_ = false;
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

void OverlayWindow::releaseIdleResources() {
    if (open_) return;
    discardRenderTarget();
    smartSelector_.releaseIdle();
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
        rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        brushCache_.clear();       // 画刷绑在渲染目标上，新建目标后必须丢弃旧缓存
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
    mergedBmp_.Reset();
    rt_.Reset();
    brushCache_.clear();
}

// 取一个纯色画刷：同色只创建一次，之后每帧直接复用（返回的是引用计数拷贝，不再新建 COM 对象）。
// 颜色按四个分量逐位比较，与 ColorF / colorFromRGB 产出的浮点值完全一致，绘制结果与逐帧新建等价。
ComPtr<ID2D1SolidColorBrush> OverlayWindow::brushFor(const D2D1_COLOR_F& color) {
    for (const auto& e : brushCache_) {
        if (e.color.r == color.r && e.color.g == color.g &&
            e.color.b == color.b && e.color.a == color.a) {
            return e.brush;
        }
    }
    ComPtr<ID2D1SolidColorBrush> brush;
    if (!rt_ || FAILED(rt_->CreateSolidColorBrush(color, &brush))) return brush;
    if (brushCache_.size() >= 128) brushCache_.clear(); // 兜底上限：颜色种类异常增多时不做无界增长
    brushCache_.push_back(BrushEntry{ color, brush });
    return brush;
}

// 取一个文字格式：同参数只创建一次（对齐方式随键值一起确定，创建时即设好），
// 避免工具条/图标标签每帧都新建 IDWriteTextFormat。
ComPtr<IDWriteTextFormat> OverlayWindow::textFormatFor(const wchar_t* family, DWRITE_FONT_WEIGHT weight,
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

void OverlayWindow::requestRepaint() {
    if (!hwnd_) return;
    const ULONGLONG now = GetTickCount64();
    if (now - lastRepaintTick_ >= kRepaintMinIntervalMs) {
        lastRepaintTick_ = now;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    if (!repaintPending_) {
        repaintPending_ = true;
        SetTimer(hwnd_, kTimerRepaint, kRepaintMinIntervalMs, nullptr);
    }
}

void OverlayWindow::applyHoverTarget(const RECT& target, bool instant) {
    // 目标没变就直接返回：鼠标在同一元素内移动时不能重置在途动画，
    // 否则每移动 1px 进度就归零，动画永远走不完（表现为黏、抖、跟不上手）
    if (hasAnimHover_ && hasHoverWin_ &&
        target.left == hoverWinRect_.left && target.top == hoverWinRect_.top &&
        target.right == hoverWinRect_.right && target.bottom == hoverWinRect_.bottom) {
        return;
    }
    hoverWinRect_ = target;
    hasHoverWin_ = (rectW(target) > 0 && rectH(target) > 0);
    if (!hasHoverWin_) {
        hasAnimHover_ = false;
        if (hwnd_) KillTimer(hwnd_, kTimerHoverAnim);
        return;
    }
    const D2D1_RECT_F dst = D2D1::RectF(
        static_cast<float>(target.left), static_cast<float>(target.top),
        static_cast<float>(target.right), static_cast<float>(target.bottom));
    if (instant || !hasAnimHover_) {
        animHoverRect_ = dst;
        hasAnimHover_ = true;
        if (hwnd_) KillTimer(hwnd_, kTimerHoverAnim);
        return;
    }
    // 已在目标位置附近（0.4px 容差）直接落位，不启动缓动
    if (std::fabs(animHoverRect_.left - dst.left) <= kHoverSnapTolerance &&
        std::fabs(animHoverRect_.top - dst.top) <= kHoverSnapTolerance &&
        std::fabs(animHoverRect_.right - dst.right) <= kHoverSnapTolerance &&
        std::fabs(animHoverRect_.bottom - dst.bottom) <= kHoverSnapTolerance) {
        animHoverRect_ = dst;
        if (hwnd_) KillTimer(hwnd_, kTimerHoverAnim);
        return;
    }
    // 时间驱动 ease-out：从当前显示位置出发，67ms 内到达目标（参考 snow-shot）
    animFromRect_ = animHoverRect_;
    animStartTick_ = GetTickCount64();
    if (hwnd_) SetTimer(hwnd_, kTimerHoverAnim, 16, nullptr);
}

void OverlayWindow::stepHoverAnim() {
    if (hasSelection_ || !hasHoverWin_ || !hasAnimHover_) {
        if (hwnd_) KillTimer(hwnd_, kTimerHoverAnim);
        return;
    }
    const D2D1_RECT_F dst = D2D1::RectF(
        static_cast<float>(hoverWinRect_.left), static_cast<float>(hoverWinRect_.top),
        static_cast<float>(hoverWinRect_.right), static_cast<float>(hoverWinRect_.bottom));
    const ULONGLONG now = GetTickCount64();
    float progress = static_cast<float>(now - animStartTick_) / static_cast<float>(kHoverAnimMs);
    if (progress >= 1.0f) {
        animHoverRect_ = dst;
        if (hwnd_) KillTimer(hwnd_, kTimerHoverAnim);
    } else {
        // snow-shot 同为二次 ease-out：easedProgress = p * (2 - p)
        const float eased = progress * (2.0f - progress);
        animHoverRect_ = D2D1::RectF(
            animFromRect_.left   + (dst.left   - animFromRect_.left)   * eased,
            animFromRect_.top    + (dst.top    - animFromRect_.top)    * eased,
            animFromRect_.right  + (dst.right  - animFromRect_.right)  * eased,
            animFromRect_.bottom + (dst.bottom - animFromRect_.bottom) * eased);
    }
    // 动画帧直接重绘：走 requestRepaint 的 16ms 节流会再叠一层延迟（16~31ms 抖动）
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void OverlayWindow::cycleHoverLevel(int step) {
    if (hasSelection_ || hoverChain_.size() <= 1) return;
    int next = std::clamp(hoverChainIdx_ + step, 0, static_cast<int>(hoverChain_.size()) - 1);
    if (next == hoverChainIdx_) return;
    hoverChainIdx_ = next;
    // 智能选区保留缓动动画；普通选区维持原本 0 动画的瞬切手感
    applyHoverTarget(hoverChain_[static_cast<size_t>(hoverChainIdx_)], !smartSelectEnabled_);
    requestRepaint();
}

void OverlayWindow::updateHoverWindow(POINT pt) {
    std::vector<RECT> newChain;

    if (!smartSelectEnabled_) {
        // 智能选区关闭：1.0 极轻量吸附（零后台线程/零控件层级跳动）
        // 候选层级：命中窗口 → 鼠标所在显示器 → 整个虚拟桌面（完全重合的层级只保留一级）
        const WindowCandidate* hit = nullptr;
        for (const auto& w : windows_) {
            if (PtInRect(&w.rect, pt)) {
                hit = &w;
                break;
            }
        }
        POINT screenPt{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top };
        const RECT monLocal = getMonitorRectForPoint(screenPt, virtualBounds_);
        const RECT deskLocal{ 0, 0, rectW(virtualBounds_), rectH(virtualBounds_) };

        auto sameRect = [](const RECT& a, const RECT& b) {
            return std::abs(a.left - b.left) <= 2 && std::abs(a.top - b.top) <= 2 &&
                   std::abs(a.right - b.right) <= 2 && std::abs(a.bottom - b.bottom) <= 2;
        };

        if (hit) newChain.push_back(hit->rect);
        if (newChain.empty() || !sameRect(newChain.back(), monLocal)) newChain.push_back(monLocal);
        if (!sameRect(newChain.back(), deskLocal)) newChain.push_back(deskLocal);
    } else {
        newChain = smartSelector_.queryAsync(pt);
        if (newChain.empty()) {
            POINT screenPt{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top };
            newChain.push_back(getMonitorRectForPoint(screenPt, virtualBounds_));
        }
    }

    // 链完全相同（精确相等）才保留用户用滚轮/Tab 手选的层级，链一变就回最细一级。
    // 对齐 snow-shot screenshotintelligentselectionmodel.cpp:92-94。
    const bool chainSame = chainsEqual1px(newChain, hoverChain_);
    hoverChain_ = std::move(newChain);
    if (!chainSame) hoverChainIdx_ = 0;
    hoverChainIdx_ = std::clamp(hoverChainIdx_, 0, static_cast<int>(hoverChain_.size()) - 1);
    applyHoverTarget(hoverChain_[static_cast<size_t>(hoverChainIdx_)], !hasAnimHover_ || !smartSelectEnabled_);
}

void OverlayWindow::clampSelection() {
    selRect_.left   = std::clamp<int>(selRect_.left, 0, screenImg_.width);
    selRect_.top    = std::clamp<int>(selRect_.top, 0, screenImg_.height);
    selRect_.right  = std::clamp<int>(selRect_.right, selRect_.left, screenImg_.width);
    selRect_.bottom = std::clamp<int>(selRect_.bottom, selRect_.top, screenImg_.height);
}

void OverlayWindow::syncSelectionBounds() {
    if (selRegion_.empty()) {
        hasSelection_ = false;
        selRect_ = {};
        selectedRegionIdx_ = -1;
        hoverRegionIdx_ = -1;
        return;
    }
    hasSelection_ = true;
    selRect_ = selRegion_.boundingRect();
    clampSelection();
    if (selectedRegionIdx_ >= selRegion_.size()) {
        selectedRegionIdx_ = selRegion_.size() - 1;
    }
    if (hoverRegionIdx_ >= selRegion_.size()) {
        hoverRegionIdx_ = -1;
    }
}

bool OverlayWindow::pointInSelection(POINT pt) const {
    if (!hasSelection_) return false;
    if (mergedMode_) {
        if (!PtInRect(&selRect_, pt)) return false;
        if (mergedHasAlpha_ && !mergedLocalRegion_.empty()) {
            return mergedLocalRegion_.contains(POINT{ pt.x - selRect_.left, pt.y - selRect_.top });
        }
        return true;
    }
    if (!selRegion_.empty()) return selRegion_.contains(pt);
    return PtInRect(&selRect_, pt) != FALSE;
}

void OverlayWindow::clearMergedState() {
    mergedMode_ = false;
    mergedHasAlpha_ = false;
    mergedImg_.reset();
    mergedBmp_.Reset();
    mergedLocalRegion_.clear();
    preMergeBounds_ = {};
}

bool OverlayWindow::ensureMergedBitmap() {
    if (!mergedMode_ || mergedImg_.empty() || !rt_) return false;
    if (mergedBmp_) return true;

    const ImageBuffer* srcPtr = &mergedImg_;
    ImageBuffer premulBuf;
    if (mergedHasAlpha_) {
        premulBuf = mergedImg_;
        for (size_t i = 0; i < premulBuf.pixels.size(); i += 4) {
            const uint32_t a = premulBuf.pixels[i + 3];
            if (a == 0) {
                premulBuf.pixels[i + 0] = premulBuf.pixels[i + 1] = premulBuf.pixels[i + 2] = 0;
            } else if (a < 255) {
                premulBuf.pixels[i + 0] = static_cast<uint8_t>((premulBuf.pixels[i + 0] * a + 127) / 255);
                premulBuf.pixels[i + 1] = static_cast<uint8_t>((premulBuf.pixels[i + 1] * a + 127) / 255);
                premulBuf.pixels[i + 2] = static_cast<uint8_t>((premulBuf.pixels[i + 2] * a + 127) / 255);
            }
        }
        srcPtr = &premulBuf;
    }
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          mergedHasAlpha_ ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);
    return SUCCEEDED(rt_->CreateBitmap(D2D1::SizeU(srcPtr->width, srcPtr->height),
                                       srcPtr->pixels.data(), static_cast<UINT32>(srcPtr->stride()),
                                       bp, &mergedBmp_)) && mergedBmp_;
}

bool OverlayWindow::commitMultiRegionsToMerged() {
    if (!hasSelection_ || mergedMode_ || !selRegion_.isMulti()) return false;
    commitTextEdit(true);
    commitDistEdit(true);
    commitWmTextEdit(true);
    closeOcrResultPanel();
    ocrOverlay_.clear();
    ocrOverlayDragging_ = false;
    origPreviewVisible_ = false;
    angleWaitingSecondArm_ = false;
    hasDraft_ = false;

    const RECT imgBounds{ 0, 0, screenImg_.width, screenImg_.height };
    const auto plan = selRegion_.buildCompactionPlan(imgBounds, 0);
    ImageBuffer merged = doc_.compose(screenImg_, selRegion_);
    if (merged.empty()) return false;

    preMergeBounds_ = selRect_;
    mergedLocalRegion_.clear();
    for (const RECT& cr : plan.compactRects) {
        mergedLocalRegion_.addRect(cr);
    }

    // 合并后的单张图锚定在原多选区中心，并夹紧到当前显示器可视范围内
    POINT centerScr{
        (selRect_.left + selRect_.right) / 2 + virtualBounds_.left,
        (selRect_.top + selRect_.bottom) / 2 + virtualBounds_.top
    };
    RECT mon = getMonitorRectForPoint(centerScr, virtualBounds_);
    const int mw = merged.width;
    const int mh = merged.height;
    int nx = (selRect_.left + selRect_.right - mw) / 2;
    int ny = (selRect_.top + selRect_.bottom - mh) / 2;
    nx = std::clamp<int>(nx, mon.left, std::max<int>(mon.left, mon.right - mw));
    ny = std::clamp<int>(ny, mon.top,  std::max<int>(mon.top,  mon.bottom - mh));

    doc_.clear();
    selectedItem_ = -1;
    hoverItem_ = -1;
    pendingSelectIdx_ = -1;

    mergedMode_ = true;
    mergedHasAlpha_ = imageHasTransparency(merged);
    mergedImg_ = std::move(merged);
    mergedBmp_.Reset();

    selRect_ = RECT{ nx, ny, nx + mw, ny + mh };
    selRegion_.setSingle(selRect_);
    addingRegion_ = false;
    hasAddPreview_ = false;
    selectedRegionIdx_ = -1;
    hoverRegionIdx_ = -1;
    InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

ImageBuffer OverlayWindow::composeActiveOutput() const {
    if (mergedMode_) {
        return doc_.composeOnMerged(mergedImg_, selRect_, mergedLocalRegion_);
    }
    return selRegion_.empty() ? doc_.compose(screenImg_, selRect_)
                              : doc_.compose(screenImg_, selRegion_);
}

void OverlayWindow::bakeSmartEraseForActiveCanvas(Annotation& item) const {
    if (!mergedMode_) {
        doc_.bakeSmartErase(item, screenImg_);
        return;
    }
    const float ox = static_cast<float>(selRect_.left);
    const float oy = static_cast<float>(selRect_.top);
    Annotation local = item;
    local.start.x -= ox; local.start.y -= oy;
    local.end.x   -= ox; local.end.y   -= oy;
    for (auto& pt : local.points) { pt.x -= ox; pt.y -= oy; }
    local.erasePatch.reset();
    local.eraseRect = {};
    // 构造不含水印的局部文档副本以支持合并图上连续抹除
    AnnotationDocument localDoc;
    for (const auto& existing : doc_.items()) {
        if (&existing == &item || existing.type != ToolType::SmartErase || !hasImage(existing.erasePatch)) continue;
        Annotation copy = existing;
        copy.start.x -= ox; copy.start.y -= oy;
        copy.end.x   -= ox; copy.end.y   -= oy;
        for (auto& pt : copy.points) { pt.x -= ox; pt.y -= oy; }
        OffsetRect(&copy.eraseRect, -selRect_.left, -selRect_.top);
        localDoc.add(std::move(copy));
    }
    localDoc.bakeSmartErase(local, mergedImg_);
    item.erasePatch = std::move(local.erasePatch);
    item.eraseRect = local.eraseRect;
    if (hasImage(item.erasePatch)) {
        OffsetRect(&item.eraseRect, selRect_.left, selRect_.top);
    }
}

void OverlayWindow::triggerAddRegionByHotkey() {
    if (!open_ || !hasSelection_ || mergedMode_ || dragMode_ != DragMode::None) return;
    POINT cur{};
    if (GetCursorPos(&cur)) {
        lastMousePt_ = POINT{ cur.x - virtualBounds_.left, cur.y - virtualBounds_.top };
    }
    if (addingRegion_) {
        toastText_ = tr(StrId::ToastAddRegionHint);
        toastUntil_ = GetTickCount64() + 2600;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
    beginAddRegion();
}

void OverlayWindow::beginAddRegion() {
    if (!hasSelection_ || addingRegion_ || mergedMode_) return;
    commitTextEdit(true);
    commitDistEdit(true);
    commitWmTextEdit(true);
    closeOcrResultPanel();
    ocrOverlay_.clear();
    ocrOverlayDragging_ = false;
    origPreviewVisible_ = false;
    angleWaitingSecondArm_ = false;
    hasDraft_ = false;
    activeTool_ = ToolType::None;
    selectedItem_ = -1;
    hoverItem_ = -1;
    hoverBtnIdx_ = -1;
    hoverSlider_ = ActiveSlider::None;
    if (selRegion_.empty() && rectW(selRect_) > 0 && rectH(selRect_) > 0) {
        selRegion_.setSingle(selRect_);
    }
    addingRegion_ = true;
    hasAddPreview_ = false;
    addPreviewRect_ = {};
    selectedRegionIdx_ = -1;
    hoverRegionIdx_ = -1;
    hasHoverWin_ = false;
    hasAnimHover_ = false;
    hoverChain_.clear();
    hoverChainIdx_ = 0;
    toastText_ = tr(StrId::ToastAddRegionHint);
    toastUntil_ = GetTickCount64() + 2600;
    SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                 MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void OverlayWindow::cancelAddRegion() {
    if (!addingRegion_) return;
    addingRegion_ = false;
    hasAddPreview_ = false;
    addPreviewRect_ = {};
    hasHoverWin_ = false;
    hasAnimHover_ = false;
    if (dragMode_ == DragMode::AddRegion) {
        dragMode_ = DragMode::None;
        ReleaseCapture();
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

bool OverlayWindow::deleteSelectedSubRegion() {
    if (!hasSelection_ || addingRegion_ || !selRegion_.isMulti()) return false;
    int targetIdx = selectedRegionIdx_;
    if (targetIdx < 0 || targetIdx >= selRegion_.size()) {
        targetIdx = hoverRegionIdx_;
    }
    if (targetIdx < 0 || targetIdx >= selRegion_.size()) return false;
    if (!selRegion_.removeAt(targetIdx)) return false;
    if (selRegion_.isMulti()) {
        selectedRegionIdx_ = std::min(targetIdx, selRegion_.size() - 1);
    } else {
        selectedRegionIdx_ = -1;
    }
    hoverRegionIdx_ = -1;
    syncSelectionBounds();
    // 同步刷新或清理已打开的 OCR 覆盖层
    if (ocrOverlay_.active()) {
        ocrOverlay_.clear();
        ocrOverlayDragging_ = false;
        origPreviewVisible_ = false;
    }
    if (isOcrResultPanelOpen()) {
        repositionOcrResultPanel(selRectScreen(), false);
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
    return true;
}

int OverlayWindow::hitTestResizeHandle(POINT pt, float dpi) const {
    if (!hasSelection_ || addingRegion_ || mergedMode_ || selRegion_.isMulti()) return -1;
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
    if (!hasSelection_ || addingRegion_ || rectW(selRect_) < 4 || rectH(selRect_) < 4) return;

    struct Spec { ActionId id; const wchar_t* tip; bool gapAfter; };
    const Spec specs[] = {
        { ActionId::GroupShape,      tr(StrId::ToolGroupShape),    false },
        { ActionId::GroupBrush,      tr(StrId::ToolGroupBrush),    false },
        { ActionId::GroupMask,       tr(StrId::ToolGroupMask),     false },
        { ActionId::ToolMagnifier,   tr(StrId::ToolMagnifier),     false },
        { ActionId::ToolStep,        tr(StrId::ToolStep),          false },
        { ActionId::ToolText,        tr(StrId::ToolText),          false },
        { ActionId::ToolWatermark,   tr(StrId::ToolWatermark),     true  },
        { ActionId::Undo,            tr(StrId::ToolUndo),          false },
        { ActionId::Redo,            tr(StrId::ToolRedo),          true  },
        { ActionId::Ocr,             tr(StrId::ToolOcr),           false },
        { ActionId::Translate,
          (getActiveAppSettings().translateProvider == TranslateOffline) ? tr(StrId::ToolTranslate) : tr(StrId::ToolTranslateOnline),
          false },
        { ActionId::QrScan,          tr(StrId::ToolQrScan),        false },
        { ActionId::AddRegion,       tr(StrId::ToolAddRegion),     false },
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
    const bool showDistBar = !showOutlineBar && !textEditing_ &&
                             ((hasSel && selType == ToolType::Distance) ||
                              (!hasSel && activeTool_ == ToolType::Distance));
    const bool showAngleBar = !showOutlineBar && !showDistBar && !textEditing_ &&
                              ((hasSel && selType == ToolType::Angle) ||
                               (!hasSel && activeTool_ == ToolType::Angle));
    const bool showWmBar = !showOutlineBar && !showDistBar && !showAngleBar && !textEditing_ &&
                           (activeTool_ == ToolType::Watermark);
    thirdBarIsDist_ = showDistBar;
    thirdBarIsAngle_ = showAngleBar;
    thirdBarIsWm_ = showWmBar;
    wmAngleTrack_ = wmAngleHit_ = {};
    wmOpacityTrack_ = wmOpacityHit_ = {};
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
    if (showOutlineBar || showDistBar || showAngleBar || showWmBar) extraH += rowGap + subH;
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
        // 1A：有选中图元时当前工具已同步切到该图元（adoptSelectedTool），
        // 工具条（按钮组 + 拖动条）一律对应该图元，与画布侧 presenter.cpp 一致；
        // 点击主工具条按钮会清掉选中并切换工具。
        const ToolType effTool = showTextStyle ? ToolType::Text
                                               : (hasSel ? selType : activeTool_);
        const bool inShapeGroup = (effTool == ToolType::Rect || effTool == ToolType::Ellipse ||
                                   effTool == ToolType::Triangle || effTool == ToolType::Line ||
                                   effTool == ToolType::Arrow || effTool == ToolType::Distance ||
                                   effTool == ToolType::Angle);
        const bool inBrushGroup = (effTool == ToolType::Pen || effTool == ToolType::Highlighter);
        const bool inMaskGroup  = (effTool == ToolType::Mosaic || effTool == ToolType::Blur || effTool == ToolType::SmartErase);
        const bool needColor = !inMaskGroup;
        subSliderIsFont_ = (showTextStyle || effTool == ToolType::Watermark);
        subSliderIsMask_ = inMaskGroup;
        subSliderIsZoom_ = (effTool == ToolType::Magnifier);

        std::vector<BarButton> tmp;
        float x = subPadX;
        if (inShapeGroup) {
            tmp.push_back(BarButton{ ActionId::ToolRect,     D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolRect),     0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolEllipse,  D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolEllipse),  0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolTriangle, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolTriangle), 0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolLine,     D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolLine),     0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolArrow,    D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolArrow),    0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolDistance, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolDistance), 0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolAngle,    D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolAngle),    0 }); x += itemS;
        } else if (inBrushGroup) {
            tmp.push_back(BarButton{ ActionId::ToolPen,         D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolPen),         0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolHighlighter, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolHighlighter), 0 }); x += itemS;
        } else if (inMaskGroup) {
            tmp.push_back(BarButton{ ActionId::ToolMosaic,     D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolMosaic),     0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolBlur,       D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolBlur),       0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::ToolSmartErase, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolSmartErase), 0 }); x += itemS + groupGap * 0.7f;
            tmp.push_back(BarButton{ ActionId::MaskBrush,      D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolMaskBrush),  0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::MaskRect,       D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolMaskRect),   0 }); x += itemS;
        } else if (effTool == ToolType::Magnifier) {
            tmp.push_back(BarButton{ ActionId::MagCircle, D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolMagCircle), 0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::MagRect,   D2D1::RectF(x, 0, x + itemS, itemS), tr(StrId::ToolMagRect),   0 }); x += itemS;
        } else if (showTextStyle) {
            const float fontBtnW = 88.0f * dpi;
            tmp.push_back(BarButton{ ActionId::TextFont,    D2D1::RectF(x, 0, x + fontBtnW, itemS), tr(StrId::ToolSelectFont),    0 }); x += fontBtnW + itemGap + 2.0f * dpi;
            tmp.push_back(BarButton{ ActionId::TextBold,    D2D1::RectF(x, 0, x + itemS, itemS),    tr(StrId::ToolBold),          0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::TextItalic,  D2D1::RectF(x, 0, x + itemS, itemS),    tr(StrId::ToolItalic),        0 }); x += itemS + itemGap;
            tmp.push_back(BarButton{ ActionId::TextOutline, D2D1::RectF(x, 0, x + itemS, itemS),    tr(StrId::ToolOutlineToggle), 0 }); x += itemS;
        } else if (effTool == ToolType::Watermark) {
            const float wmTxtW = 92.0f * dpi;
            const float fontBtnW = 72.0f * dpi;
            tmp.push_back(BarButton{ ActionId::WatermarkText, D2D1::RectF(x, 0, x + wmTxtW, itemS),   tr(StrId::WatermarkTextTip), 0 }); x += wmTxtW + itemGap + 2.0f * dpi;
            tmp.push_back(BarButton{ ActionId::TextFont,      D2D1::RectF(x, 0, x + fontBtnW, itemS), tr(StrId::ToolSelectFont),   0 }); x += fontBtnW;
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
    } else if (showDistBar) {
        // 距离工具第三行设置条：[自定义数值框] | [mm | cm | m | km | ⋮] | [2 位小数 ▾]
        std::vector<BarButton> tmp;
        float x = subPadX;
        const float valW = 58.0f * dpi;
        tmp.push_back(BarButton{ ActionId::DistCustom, D2D1::RectF(x, 0, x + valW, itemS), tr(StrId::DistCustomTip), 0 });
        x += valW + groupGap;

        const float uMmW = 30.0f * dpi, uCmW = 30.0f * dpi, uMW = 24.0f * dpi, uKmW = 30.0f * dpi, uMoreW = 28.0f * dpi;
        const float uGap = 2.0f * dpi;
        tmp.push_back(BarButton{ ActionId::DistUnitMm,   D2D1::RectF(x, 0, x + uMmW,   itemS), L"mm", 0 }); x += uMmW + uGap;
        tmp.push_back(BarButton{ ActionId::DistUnitCm,   D2D1::RectF(x, 0, x + uCmW,   itemS), L"cm", 0 }); x += uCmW + uGap;
        tmp.push_back(BarButton{ ActionId::DistUnitM,    D2D1::RectF(x, 0, x + uMW,    itemS), L"m",  0 }); x += uMW  + uGap;
        tmp.push_back(BarButton{ ActionId::DistUnitKm,   D2D1::RectF(x, 0, x + uKmW,   itemS), L"km", 0 }); x += uKmW + uGap;
        tmp.push_back(BarButton{ ActionId::DistUnitMore, D2D1::RectF(x, 0, x + uMoreW, itemS), tr(StrId::DistMoreUnits), 0 });
        x += uMoreW + groupGap;

        const float decW = 78.0f * dpi;
        tmp.push_back(BarButton{ ActionId::DistDecimals, D2D1::RectF(x, 0, x + decW, itemS), tr(StrId::DistDecTip), 0 });
        x += decW;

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
    } else if (showAngleBar) {
        // 角度工具第三行设置条：[360° | 180°] | [° | rad] | [整数 ▾]
        std::vector<BarButton> tmp;
        float x = subPadX;
        const float uGap = 2.0f * dpi;
        const float rW = 42.0f * dpi;
        tmp.push_back(BarButton{ ActionId::Angle360, D2D1::RectF(x, 0, x + rW, itemS), tr(StrId::AngleRange360), 0 }); x += rW + uGap;
        tmp.push_back(BarButton{ ActionId::Angle180, D2D1::RectF(x, 0, x + rW, itemS), tr(StrId::AngleRange180), 0 }); x += rW + groupGap;

        const float degW = 30.0f * dpi, radW = 36.0f * dpi;
        tmp.push_back(BarButton{ ActionId::AngleDeg, D2D1::RectF(x, 0, x + degW, itemS), tr(StrId::AngleUnitDeg), 0 }); x += degW + uGap;
        tmp.push_back(BarButton{ ActionId::AngleRad, D2D1::RectF(x, 0, x + radW, itemS), tr(StrId::AngleUnitRad), 0 }); x += radW + groupGap;

        const float decW = 78.0f * dpi;
        tmp.push_back(BarButton{ ActionId::AngleDecimals, D2D1::RectF(x, 0, x + decW, itemS), tr(StrId::DistDecTip), 0 });
        x += decW;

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
    } else if (showWmBar) {
        // 水印第三行专属参数条：[角度 滑块 -180°..180°] | [透明 滑块 5%..100%] | [清除]
        float x = subPadX;
        const float lblW = 30.0f * dpi;
        const float slW = 92.0f * dpi;
        const float valW = 36.0f * dpi;

        x += lblW + 4.0f * dpi;
        const float angRelL = x;
        const float angRelR = angRelL + slW;
        x = angRelR + 6.0f * dpi + valW + groupGap;

        x += lblW + 4.0f * dpi;
        const float opaRelL = x;
        const float opaRelR = opaRelL + slW;
        x = opaRelR + 6.0f * dpi + valW + groupGap;

        const float clrW = 68.0f * dpi;
        BarButton clrBtn{ ActionId::WatermarkClear, D2D1::RectF(x, 0, x + clrW, itemS), tr(StrId::WatermarkClear), 0 };
        x += clrW;

        const float ow = x + subPadX;
        float ox = std::clamp(subBarRect_.left, static_cast<float>(mon.left) + margin,
                              std::max(static_cast<float>(mon.left) + margin, static_cast<float>(mon.right) - ow - margin));
        float oy = subAbove ? (subBarRect_.top - rowGap - subH) : (subBarRect_.bottom + rowGap);
        outlineBarRect_ = D2D1::RectF(ox, oy, ox + ow, oy + subH);
        const float iy = oy + (subH - itemS) * 0.5f;
        clrBtn.rect.left += ox; clrBtn.rect.right += ox;
        clrBtn.rect.top = iy; clrBtn.rect.bottom = iy + itemS;
        outlineButtons_.push_back(clrBtn);

        const float midY = oy + subH * 0.5f;
        const float trackHalfH = 2.2f * dpi;
        wmAngleTrack_   = D2D1::RectF(ox + angRelL, midY - trackHalfH, ox + angRelR, midY + trackHalfH);
        wmAngleHit_     = D2D1::RectF(ox + angRelL - 8.0f * dpi, oy, ox + angRelR + 8.0f * dpi, oy + subH);
        wmOpacityTrack_ = D2D1::RectF(ox + opaRelL, midY - trackHalfH, ox + opaRelR, midY + trackHalfH);
        wmOpacityHit_   = D2D1::RectF(ox + opaRelL - 8.0f * dpi, oy, ox + opaRelR + 8.0f * dpi, oy + subH);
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
    // 分组按钮动态显示当前记住的子工具图标；有选中图元且属于该组时显示选中项图标
    const bool hasSel = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()));
    const ToolType selT = hasSel ? doc_.items()[selectedItem_].type : ToolType::None;
    const bool selInShape = hasSel && (selT == ToolType::Rect || selT == ToolType::Ellipse ||
                                       selT == ToolType::Triangle || selT == ToolType::Line ||
                                       selT == ToolType::Arrow || selT == ToolType::Distance ||
                                       selT == ToolType::Angle);
    const bool selInBrush = hasSel && (selT == ToolType::Pen || selT == ToolType::Highlighter);
    const bool selInMask  = hasSel && (selT == ToolType::Mosaic || selT == ToolType::Blur ||
                                       selT == ToolType::SmartErase);
    if (id == ActionId::GroupShape) {
        const ToolType t = selInShape ? selT : lastShapeTool_;
        id = (t == ToolType::Ellipse)  ? ActionId::ToolEllipse
           : (t == ToolType::Triangle) ? ActionId::ToolTriangle
           : (t == ToolType::Line)     ? ActionId::ToolLine
           : (t == ToolType::Arrow)    ? ActionId::ToolArrow
           : (t == ToolType::Distance) ? ActionId::ToolDistance
           : (t == ToolType::Angle)    ? ActionId::ToolAngle
                                       : ActionId::ToolRect;
    } else if (id == ActionId::GroupBrush) {
        const ToolType t = selInBrush ? selT : lastBrushTool_;
        id = (t == ToolType::Highlighter) ? ActionId::ToolHighlighter : ActionId::ToolPen;
    } else if (id == ActionId::GroupMask) {
        const ToolType t = selInMask ? selT : lastMaskTool_;
        id = (t == ToolType::Blur) ? ActionId::ToolBlur
           : (t == ToolType::SmartErase) ? ActionId::ToolSmartErase
           : ActionId::ToolMosaic;
    }

    ComPtr<ID2D1SolidColorBrush> br = brushFor(color);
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
    case ActionId::ToolTriangle: {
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
            rt_->DrawGeometry(geo.Get(), br.Get(), sw, st.Get());
        }
        break;
    }
    case ActionId::ToolDistance: {
        // 标尺测距图标：主轴 + 两端垂直端帽 + 中间短刻度
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        D2D1_MATRIX_3X2_F oldXf{};
        rt_->GetTransform(&oldXf);
        rt_->SetTransform(D2D1::Matrix3x2F::Rotation(-45.0f, D2D1::Point2F(cx, cy)) * oldXf);
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.95f, cy), D2D1::Point2F(cx + s * 0.95f, cy), br.Get(), sw * 0.92f, st.Get());
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.95f, cy - s * 0.48f), D2D1::Point2F(cx - s * 0.95f, cy + s * 0.48f), br.Get(), sw * 0.92f, st.Get());
        rt_->DrawLine(D2D1::Point2F(cx + s * 0.95f, cy - s * 0.48f), D2D1::Point2F(cx + s * 0.95f, cy + s * 0.48f), br.Get(), sw * 0.92f, st.Get());
        rt_->DrawLine(D2D1::Point2F(cx, cy - s * 0.28f), D2D1::Point2F(cx, cy + s * 0.28f), br.Get(), sw * 0.80f, st.Get());
        rt_->SetTransform(oldXf);
        break;
    }
    case ActionId::ToolWatermark: {
        // 斜排水印印记图标：圆角画框 + 斜向水印条纹
        D2D1_RECT_F box = D2D1::RectF(cx - s * 0.92f, cy - s * 0.80f, cx + s * 0.92f, cy + s * 0.80f);
        rt_->DrawRoundedRectangle(D2D1::RoundedRect(box, 2.2f * dpi, 2.2f * dpi), br.Get(), sw * 0.92f);
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.56f, cy + s * 0.02f), D2D1::Point2F(cx + s * 0.08f, cy - s * 0.44f), br.Get(), sw * 0.9f, st.Get());
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.14f, cy + s * 0.44f), D2D1::Point2F(cx + s * 0.56f, cy - s * 0.06f), br.Get(), sw * 0.9f, st.Get());
        break;
    }
    case ActionId::ToolAngle: {
        // 角度测量图标：两条锐角射线 + 内侧圆弧
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        D2D1_POINT_2F v{ cx - s * 0.85f, cy + s * 0.72f };
        D2D1_POINT_2F a1{ cx + s * 0.90f, cy + s * 0.72f };
        D2D1_POINT_2F a2{ cx + s * 0.55f, cy - s * 0.80f };
        rt_->DrawLine(v, a1, br.Get(), sw, st.Get());
        rt_->DrawLine(v, a2, br.Get(), sw, st.Get());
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
            rt_->DrawGeometry(geo.Get(), br.Get(), sw * 0.82f, st.Get());
        }
        break;
    }
    case ActionId::ToolLine:
        rt_->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.7f), D2D1::Point2F(cx + s, cy - s * 0.7f), br.Get(), sw);
        break;
    case ActionId::ToolArrow:
        rt_->DrawLine(D2D1::Point2F(cx - s, cy + s * 0.7f), D2D1::Point2F(cx + s, cy - s * 0.7f), br.Get(), sw);
        rt_->DrawLine(D2D1::Point2F(cx + s, cy - s * 0.7f), D2D1::Point2F(cx + s * 0.1f, cy - s * 0.7f), br.Get(), sw);
        rt_->DrawLine(D2D1::Point2F(cx + s, cy - s * 0.7f), D2D1::Point2F(cx + s, cy + s * 0.2f), br.Get(), sw);
        break;
    case ActionId::ToolPen: {
        // 45° 斜放铅笔轮廓图标（右上圆头橡皮擦 + 分隔杠 + 笔杆 + 左下笔尖）
        D2D1_MATRIX_3X2_F oldXf{};
        rt_->GetTransform(&oldXf);
        rt_->SetTransform(D2D1::Matrix3x2F::Rotation(-45.0f, D2D1::Point2F(cx, cy)) * oldXf);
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
            rt_->DrawGeometry(geo.Get(), br.Get(), sw * 0.92f, st.Get());
        }
        rt_->DrawLine(D2D1::Point2F(sepX, cy - h), D2D1::Point2F(sepX, cy + h), br.Get(), sw * 0.88f, st.Get());
        rt_->SetTransform(oldXf);
        break;
    }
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
    case ActionId::AddRegion: {
        // 多区域添加图标：左上选区方框（虚线角框） + 右下角清晰加号「+」
        ComPtr<ID2D1StrokeStyle> st;
        D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
        gfx().d2d->CreateStrokeStyle(sp, nullptr, 0, &st);
        const float x0 = cx - s * 0.92f;
        const float y0 = cy - s * 0.86f;
        const float x1 = cx + s * 0.42f;
        const float y1 = cy + s * 0.36f;
        // 左上完整选区 L 框 + 右上/左下短边（右下留空给加号）
        rt_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y0), br.Get(), sw * 0.92f, st.Get());
        rt_->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x0, y1), br.Get(), sw * 0.92f, st.Get());
        rt_->DrawLine(D2D1::Point2F(x1, y0), D2D1::Point2F(x1, y0 + s * 0.46f), br.Get(), sw * 0.92f, st.Get());
        rt_->DrawLine(D2D1::Point2F(x0, y1), D2D1::Point2F(x0 + s * 0.46f, y1), br.Get(), sw * 0.92f, st.Get());
        // 右下角「+」号
        const float px = cx + s * 0.46f;
        const float py = cy + s * 0.44f;
        const float pr = s * 0.44f;
        rt_->DrawLine(D2D1::Point2F(px - pr, py), D2D1::Point2F(px + pr, py), br.Get(), sw * 1.0f, st.Get());
        rt_->DrawLine(D2D1::Point2F(px, py - pr), D2D1::Point2F(px, py + pr), br.Get(), sw * 1.0f, st.Get());
        break;
    }
    case ActionId::ToolSmartErase: {
        // 矢量斜放橡皮擦图标（斜切机身 + 中缝 + 底部擦除基线）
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
            rt_->DrawGeometry(geo.Get(), br.Get(), sw * 0.95f);
        }
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.48f, cy - s * 0.22f),
                      D2D1::Point2F(cx + s * 0.46f, cy + s * 0.36f), br.Get(), sw * 0.85f);
        rt_->DrawLine(D2D1::Point2F(cx - s * 0.86f, cy + s * 0.82f),
                      D2D1::Point2F(cx + s * 0.86f, cy + s * 0.82f), br.Get(), sw * 0.9f);
        break;
    }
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
    case ActionId::MagCircle:
        // 圆形放大镜图标
        rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.84f, s * 0.84f), br.Get(), sw);
        break;
    case ActionId::MagRect:
        // 方形放大镜图标（圆角矩形）
        rt_->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx - s * 0.90f, cy - s * 0.72f, cx + s * 0.90f, cy + s * 0.72f), 2.5f * dpi, 2.5f * dpi),
            br.Get(), sw);
        break;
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
        size_t glen = wcslen(glyph);
        float fsz = (glen >= 3) ? (9.5f * dpi)
                  : (glen == 2) ? (11.0f * dpi)
                  : ((id == ActionId::Ocr || id == ActionId::Translate || id == ActionId::QrScan ||
                      id == ActionId::ScrollCapture || id == ActionId::Pin || id == ActionId::Save)
                     ? 12.5f * dpi : 15.0f * dpi);
        ComPtr<IDWriteTextFormat> fmt = textFormatFor(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_BOLD,
                                                      DWRITE_FONT_STYLE_NORMAL, fsz, L"zh-CN",
                                                      DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (fmt) {
            rt_->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), fmt.Get(), rc, br.Get());
        }
        break;
    }
    default:
        break;
    }
}

void OverlayWindow::drawMagnifier(float dpi) {
    // 仅在未确认选区、添加新区域或拖拽选区/缩放手柄时显示放大镜
    if (hasSelection_ && !addingRegion_ && dragMode_ != DragMode::NewSelection && dragMode_ != DragMode::ResizeSelection) return;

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

    ComPtr<ID2D1SolidColorBrush> bgBr      = brushFor(D2D1::ColorF(0x111827, 0.94f));
    ComPtr<ID2D1SolidColorBrush> borderBr  = brushFor(D2D1::ColorF(0xFFFFFF, 0.85f));
    ComPtr<ID2D1SolidColorBrush> textBr    = brushFor(D2D1::ColorF(0xF8FAFC, 1.0f));
    ComPtr<ID2D1SolidColorBrush> dimBr     = brushFor(D2D1::ColorF(0x94A3B8, 0.95f));
    ComPtr<ID2D1SolidColorBrush> accentBr  = brushFor(D2D1::ColorF(0x38BDF8, 0.95f));
    ComPtr<ID2D1SolidColorBrush> swatchBr;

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
    const bool useMultiChrome = hasSelection_ && (selRegion_.isMulti() || addingRegion_);
    RECT activeRc = hasSelection_ ? selRect_ : (hasHoverWin_ ? hoverWinRect_ : RECT{});
    const RECT* previewPtr = nullptr;
    if (addingRegion_ && dragMode_ == DragMode::AddRegion &&
        hasAddPreview_ && rectW(addPreviewRect_) > 0 && rectH(addPreviewRect_) > 0) {
        previewPtr = &addPreviewRect_;
        activeRc.left   = std::min(activeRc.left, previewPtr->left);
        activeRc.top    = std::min(activeRc.top, previewPtr->top);
        activeRc.right  = std::max(activeRc.right, previewPtr->right);
        activeRc.bottom = std::max(activeRc.bottom, previewPtr->bottom);
    }
    if (rectW(activeRc) <= 0 || rectH(activeRc) <= 0) return;

    ComPtr<ID2D1SolidColorBrush> borderBr = brushFor(D2D1::ColorF(0x38BDF8, 1.0f));
    ComPtr<ID2D1SolidColorBrush> whiteBr  = brushFor(D2D1::ColorF(1, 1, 1, 1));
    ComPtr<ID2D1SolidColorBrush> pillBgBr = brushFor(D2D1::ColorF(0x0F172A, 0.86f));

    D2D1_RECT_F r = hasSelection_
        ? D2D1::RectF((float)activeRc.left, (float)activeRc.top, (float)activeRc.right, (float)activeRc.bottom)
        : (hasAnimHover_ ? animHoverRect_
                         : D2D1::RectF((float)activeRc.left, (float)activeRc.top, (float)activeRc.right, (float)activeRc.bottom));

    if (useMultiChrome) {
        // 多选区/添加态：绘制布尔并集后的干净外轮廓（重叠矩形自动融合，无内部十字接缝）
        if (auto unionGeo = selRegion_.buildUnionGeometry(gfx().d2d.Get(), previewPtr)) {
            rt_->DrawGeometry(unionGeo.Get(), borderBr.Get(), 1.8f * dpi);
        }

        ComPtr<ID2D1StrokeStyle> dashStyle;
        D2D1_STROKE_STYLE_PROPERTIES dsp = D2D1::StrokeStyleProperties();
        dsp.dashStyle = D2D1_DASH_STYLE_DASH;
        gfx().d2d->CreateStrokeStyle(dsp, nullptr, 0, &dashStyle);

        // 添加态下给正在拖拽/悬停的新区域加淡青虚线预览提示
        if (previewPtr) {
            ComPtr<ID2D1SolidColorBrush> prevBr;
            rt_->CreateSolidColorBrush(D2D1::ColorF(0x7DD3FC, 0.92f), &prevBr);
            D2D1_RECT_F pr = D2D1::RectF((float)previewPtr->left, (float)previewPtr->top,
                                         (float)previewPtr->right, (float)previewPtr->bottom);
            rt_->DrawRectangle(pr, prevBr.Get(), 1.4f * dpi, dashStyle.Get());
        }

        // 多选区常规态（无标注工具）：高亮选中的子区域（支持拖动与按 Del 删除）及悬停子区域
        if (!addingRegion_ && selRegion_.isMulti() && activeTool_ == ToolType::None) {
            if (hoverRegionIdx_ >= 0 && hoverRegionIdx_ < selRegion_.size() && hoverRegionIdx_ != selectedRegionIdx_) {
                RECT hr = selRegion_.rectAt(hoverRegionIdx_);
                ComPtr<ID2D1SolidColorBrush> hovBr;
                rt_->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 0.62f), &hovBr);
                rt_->DrawRectangle(D2D1::RectF((float)hr.left, (float)hr.top, (float)hr.right, (float)hr.bottom),
                                   hovBr.Get(), 1.2f * dpi, dashStyle.Get());
            }
            if (selectedRegionIdx_ >= 0 && selectedRegionIdx_ < selRegion_.size()) {
                RECT sr = selRegion_.rectAt(selectedRegionIdx_);
                D2D1_RECT_F srf = D2D1::RectF((float)sr.left, (float)sr.top, (float)sr.right, (float)sr.bottom);
                ComPtr<ID2D1SolidColorBrush> selSubBr;
                rt_->CreateSolidColorBrush(D2D1::ColorF(0xFACC15, 0.95f), &selSubBr);
                rt_->DrawRectangle(srf, selSubBr.Get(), 1.6f * dpi, dashStyle.Get());
                const float hs = 3.2f * dpi;
                const D2D1_POINT_2F corners[4] = {
                    { srf.left, srf.top }, { srf.right, srf.top },
                    { srf.right, srf.bottom }, { srf.left, srf.bottom }
                };
                for (const auto& p : corners) {
                    D2D1_RECT_F cr = D2D1::RectF(p.x - hs, p.y - hs, p.x + hs, p.y + hs);
                    rt_->FillRectangle(cr, whiteBr.Get());
                    rt_->DrawRectangle(cr, selSubBr.Get(), 1.2f * dpi);
                }
            }
        }
    } else if (mergedMode_) {
        // 已合并成单张合并图：异形图沿真实异形外轮廓画 2px 实线蓝框，矩形图画标准 2px 实线蓝框
        if (mergedHasAlpha_ && !mergedLocalRegion_.empty()) {
            if (auto localGeo = mergedLocalRegion_.buildUnionGeometry(gfx().d2d.Get())) {
                ComPtr<ID2D1TransformedGeometry> scrGeo;
                if (SUCCEEDED(gfx().d2d->CreateTransformedGeometry(
                        localGeo.Get(),
                        D2D1::Matrix3x2F::Translation(static_cast<float>(selRect_.left), static_cast<float>(selRect_.top)),
                        &scrGeo)) && scrGeo) {
                    rt_->DrawGeometry(scrGeo.Get(), borderBr.Get(), 2.0f * dpi);
                }
            }
        } else {
            rt_->DrawRectangle(r, borderBr.Get(), 2.0f * dpi);
        }
    } else {
        rt_->DrawRectangle(r, borderBr.Get(), (hasSelection_ ? 1.5f : 2.5f) * dpi);

        // 8 个缩放控制点（仅单选区模式显示）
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
    }

    // 顶部尺寸胶囊（智能选区多层级附带 [当前/总层]；多选区实时显示紧凑合并后的最终尺寸与区域数）
    wchar_t sizeText[64]{};
    const bool showLayerBadge = (!hasSelection_ && dragMode_ == DragMode::None && hoverChain_.size() > 1);
    const int regCount = selRegion_.size() + (previewPtr ? 1 : 0);
    if (showLayerBadge) {
        swprintf_s(sizeText, L"%d × %d  [%d/%zu]", rectW(activeRc), rectH(activeRc),
                   hoverChainIdx_ + 1, hoverChain_.size());
    } else if (hasSelection_ && regCount > 1) {
        SelectionRegion tmpReg = selRegion_;
        if (previewPtr) tmpReg.addRect(*previewPtr);
        auto plan = tmpReg.buildCompactionPlan(RECT{ 0, 0, screenImg_.width, screenImg_.height }, 0);
        int dispW = plan.outputWidth > 0 ? plan.outputWidth : rectW(activeRc);
        int dispH = plan.outputHeight > 0 ? plan.outputHeight : rectH(activeRc);
        swprintf_s(sizeText, L"%d × %d  (%d)", dispW, dispH, regCount);
    } else {
        swprintf_s(sizeText, L"%d × %d", rectW(activeRc), rectH(activeRc));
    }
    const float pillW = (showLayerBadge ? 142.0f : (hasSelection_ && regCount > 1 ? 124.0f : 96.0f)) * dpi;
    const float pillH = 24.0f * dpi;
    float py = r.top - pillH - 6.0f * dpi;
    if (py < 4.0f) py = r.top + 6.0f * dpi;
    D2D1_RECT_F pill = D2D1::RectF(r.left, py, r.left + pillW, py + pillH);
    rt_->FillRoundedRectangle(D2D1::RoundedRect(pill, 5.0f * dpi, 5.0f * dpi), pillBgBr.Get());

    ComPtr<IDWriteTextFormat> fmt = textFormatFor(L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                  DWRITE_FONT_STYLE_NORMAL, 12.0f * dpi, L"en-US",
                                                  DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (fmt) {
        rt_->DrawTextW(sizeText, static_cast<UINT32>(wcslen(sizeText)), fmt.Get(), pill, whiteBr.Get());
    }
}

void OverlayWindow::drawToolbar(float dpi) {
    if (!hasSelection_ || mainButtons_.empty()) return;

    // 有选中图元时，工具条图标（高亮态）对应该图元；未选中时仍按当前工具
    const ToolType effTool = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()))
                           ? doc_.items()[selectedItem_].type : activeTool_;

    ComPtr<ID2D1SolidColorBrush> barBg     = brushFor(D2D1::ColorF(0x1E293B, 0.94f));
    ComPtr<ID2D1SolidColorBrush> barBorder = brushFor(D2D1::ColorF(0x475569, 0.85f));
    ComPtr<ID2D1SolidColorBrush> hoverBg   = brushFor(D2D1::ColorF(0x334155, 0.95f));
    ComPtr<ID2D1SolidColorBrush> activeBg  = brushFor(D2D1::ColorF(0x0284C7, 0.95f));

    auto isToolActive = [&](ActionId id) -> bool {
        return (id == ActionId::GroupShape && (effTool == ToolType::Rect || effTool == ToolType::Ellipse ||
                                               effTool == ToolType::Triangle || effTool == ToolType::Line ||
                                               effTool == ToolType::Arrow || effTool == ToolType::Distance ||
                                               effTool == ToolType::Angle)) ||
               (id == ActionId::GroupBrush && (effTool == ToolType::Pen || effTool == ToolType::Highlighter)) ||
               (id == ActionId::GroupMask  && (effTool == ToolType::Mosaic || effTool == ToolType::Blur || effTool == ToolType::SmartErase)) ||
               (id == ActionId::ToolRect        && effTool == ToolType::Rect) ||
               (id == ActionId::ToolEllipse     && effTool == ToolType::Ellipse) ||
               (id == ActionId::ToolTriangle    && effTool == ToolType::Triangle) ||
               (id == ActionId::ToolLine        && effTool == ToolType::Line) ||
               (id == ActionId::ToolArrow       && effTool == ToolType::Arrow) ||
               (id == ActionId::ToolDistance    && effTool == ToolType::Distance) ||
               (id == ActionId::ToolAngle       && effTool == ToolType::Angle) ||
               (id == ActionId::ToolPen         && effTool == ToolType::Pen) ||
               (id == ActionId::ToolHighlighter && effTool == ToolType::Highlighter) ||
               (id == ActionId::ToolMosaic      && effTool == ToolType::Mosaic) ||
               (id == ActionId::ToolBlur        && effTool == ToolType::Blur) ||
               (id == ActionId::ToolSmartErase  && effTool == ToolType::SmartErase) ||
               (id == ActionId::ToolMagnifier   && effTool == ToolType::Magnifier) ||
               (id == ActionId::ToolStep        && effTool == ToolType::Step) ||
               (id == ActionId::ToolText        && effTool == ToolType::Text) ||
               (id == ActionId::ToolWatermark   && effTool == ToolType::Watermark);
    };

    rt_->FillRoundedRectangle(D2D1::RoundedRect(mainBarRect_, 8.0f * dpi, 8.0f * dpi), barBg.Get());
    rt_->DrawRoundedRectangle(D2D1::RoundedRect(mainBarRect_, 8.0f * dpi, 8.0f * dpi), barBorder.Get(), 1.0f * dpi);

    ComPtr<ID2D1SolidColorBrush> badgeBr       = brushFor(D2D1::ColorF(0x94A3B8, 0.90f));
    ComPtr<ID2D1SolidColorBrush> badgeActiveBr = brushFor(D2D1::ColorF(0xE0F2FE, 0.95f));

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
        else if (b.id == ActionId::Ocr && (ocrBusy_ || (ocrOverlay_.active() && !ocrOverlay_.isTranslateMode()))) iconCol = D2D1::ColorF(0x38BDF8);
        else if (b.id == ActionId::Translate && (translateBusy_ || (ocrOverlay_.active() && ocrOverlay_.isTranslateMode()))) iconCol = D2D1::ColorF(0x38BDF8);
        else if (b.id == ActionId::Undo && !doc_.canUndo()) iconCol = D2D1::ColorF(0x64748B);
        else if (b.id == ActionId::Redo && !doc_.canRedo()) iconCol = D2D1::ColorF(0x64748B);
        else if (b.id == ActionId::AddRegion && mergedMode_) iconCol = D2D1::ColorF(0x64748B);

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

        ComPtr<ID2D1SolidColorBrush> dotBr  = brushFor(D2D1::ColorF(0xE2E8F0));
        ComPtr<ID2D1SolidColorBrush> ringBr = brushFor(D2D1::ColorF(0x38BDF8));

        ComPtr<IDWriteTextFormat> lblFmt = textFormatFor(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_NORMAL,
                                                         DWRITE_FONT_STYLE_NORMAL, 11.5f * dpi, L"zh-CN",
                                                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        const bool hasSel = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()));
        const bool selIsText = hasSel && doc_.items()[selectedItem_].type == ToolType::Text;
        bool curBold    = textEditing_ ? textBold_    : (selIsText ? doc_.items()[selectedItem_].bold    : activeBold_);
        bool curItalic  = textEditing_ ? textItalic_  : (selIsText ? doc_.items()[selectedItem_].italic  : activeItalic_);
        bool curOutline = textEditing_ ? textOutline_ : (selIsText ? doc_.items()[selectedItem_].outline : activeOutline_);
        uint32_t curCol = (activeTool_ == ToolType::Watermark) ? activeWmColor_
                        : (textEditing_ ? textColor_ : (hasSel ? doc_.items()[selectedItem_].colorRgb : colorFor(activeTool_)));

        auto drawCustomColorWheel = [&](float cx, float cy, float r, uint32_t selectedRgb, bool isCustomSelected) {
            // 四色象限色环 + 中心显示当前色，直观辨识“自选颜色”
            const uint32_t segCols[4] = { 0xEF4444, 0xF59E0B, 0x22C55E, 0x3B82F6 };
            const float off = r * 0.36f;
            const float sr = r * 0.45f;
            const D2D1_POINT_2F offs[4] = { {-off, -off}, {off, -off}, {off, off}, {-off, off} };
            for (int k = 0; k < 4; ++k) {
                ComPtr<ID2D1SolidColorBrush> sb = brushFor(colorFromRGB(segCols[k]));
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + offs[k].x, cy + offs[k].y), sr, sr), sb.Get());
            }
            ComPtr<ID2D1SolidColorBrush> midBr = brushFor(colorFromRGB(selectedRgb));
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

            ComPtr<ID2D1SolidColorBrush> railBr  = brushFor(D2D1::ColorF(0x475569, 0.95f));
            ComPtr<ID2D1SolidColorBrush> fillBr  = brushFor(D2D1::ColorF(0x22C55E, 0.98f));
            ComPtr<ID2D1SolidColorBrush> thumbBr = brushFor(D2D1::ColorF(0xF8FAFC, 1.0f));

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
                b.id == ActionId::ToolTriangle || b.id == ActionId::ToolLine ||
                b.id == ActionId::ToolArrow || b.id == ActionId::ToolDistance ||
                b.id == ActionId::ToolAngle ||
                b.id == ActionId::ToolPen || b.id == ActionId::ToolHighlighter ||
                b.id == ActionId::ToolMosaic || b.id == ActionId::ToolBlur || b.id == ActionId::ToolSmartErase ||
                b.id == ActionId::MaskBrush || b.id == ActionId::MaskRect ||
                b.id == ActionId::MagCircle || b.id == ActionId::MagRect) {
                const ToolType curT = effTool;
                bool curBrush = hasSel
                    ? (!doc_.items()[selectedItem_].points.empty() &&
                       (doc_.items()[selectedItem_].type == ToolType::Mosaic ||
                        doc_.items()[selectedItem_].type == ToolType::Blur ||
                        doc_.items()[selectedItem_].type == ToolType::SmartErase))
                    : maskBrushMode_;
                bool curMagRect = (hasSel && doc_.items()[selectedItem_].type == ToolType::Magnifier)
                                ? doc_.items()[selectedItem_].magnifierRect
                                : magnifierRectMode_;
                bool on = (b.id == ActionId::ToolRect        && curT == ToolType::Rect) ||
                          (b.id == ActionId::ToolEllipse     && curT == ToolType::Ellipse) ||
                          (b.id == ActionId::ToolTriangle    && curT == ToolType::Triangle) ||
                          (b.id == ActionId::ToolLine        && curT == ToolType::Line) ||
                          (b.id == ActionId::ToolArrow       && curT == ToolType::Arrow) ||
                          (b.id == ActionId::ToolDistance    && curT == ToolType::Distance) ||
                          (b.id == ActionId::ToolAngle       && curT == ToolType::Angle) ||
                          (b.id == ActionId::ToolPen         && curT == ToolType::Pen) ||
                          (b.id == ActionId::ToolHighlighter && curT == ToolType::Highlighter) ||
                          (b.id == ActionId::ToolMosaic      && curT == ToolType::Mosaic) ||
                          (b.id == ActionId::ToolBlur        && curT == ToolType::Blur) ||
                          (b.id == ActionId::ToolSmartErase  && curT == ToolType::SmartErase) ||
                          (b.id == ActionId::MaskBrush       && curBrush) ||
                          (b.id == ActionId::MaskRect        && !curBrush) ||
                          (b.id == ActionId::MagCircle       && !curMagRect) ||
                          (b.id == ActionId::MagRect         && curMagRect);
                if (on) rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), activeBg.Get());
                else if (hov) rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), hoverBg.Get());
                drawToolIcon(b.id, b.rect, D2D1::ColorF(0xF1F5F9), dpi);
            } else if (b.id == ActionId::WatermarkText) {
                ComPtr<ID2D1SolidColorBrush> boxBg, boxBd;
                rt_->CreateSolidColorBrush(wmEditing_ ? D2D1::ColorF(0x0F172A, 0.94f)
                                                      : (hov ? D2D1::ColorF(0x334155, 0.98f) : D2D1::ColorF(0x0F172A, 0.65f)), &boxBg);
                rt_->CreateSolidColorBrush(wmEditing_ ? D2D1::ColorF(0x38BDF8, 1.0f)
                                                      : (hov ? D2D1::ColorF(0x38BDF8, 0.90f) : D2D1::ColorF(0x64748B, 0.85f)), &boxBd);
                rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), boxBg.Get());
                rt_->DrawRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), boxBd.Get(), (wmEditing_ ? 1.5f : 1.0f) * dpi);

                D2D1_RECT_F trc = D2D1::RectF(b.rect.left + 6.0f * dpi, b.rect.top, b.rect.right - 6.0f * dpi, b.rect.bottom);
                std::wstring dispTxt;
                if (wmEditing_) {
                    size_t cp = std::min(wmEditCaret_, wmEditBuf_.size());
                    dispTxt = wmEditBuf_.substr(0, cp) + wmImeComp_ + wmEditBuf_.substr(cp);
                } else {
                    dispTxt = activeWmText_;
                }
                ComPtr<IDWriteTextFormat> wf;
                if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                             11.5f * dpi, L"zh-CN", &wf))) {
                    wf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                    wf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    wf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                    float tw = std::max(4.0f, trc.right - trc.left);
                    float th = std::max(4.0f, trc.bottom - trc.top);
                    ComPtr<IDWriteTextLayout> wLayout;
                    if (SUCCEEDED(gfx().dwrite->CreateTextLayout(dispTxt.c_str(), static_cast<UINT32>(dispTxt.size()),
                                                                 wf.Get(), tw, th, &wLayout)) && wLayout) {
                        if (wmEditing_ && wmImeComp_.empty() && wmEditAnchor_ != wmEditCaret_ && !dispTxt.empty()) {
                            size_t s0 = std::min(std::min(wmEditAnchor_, wmEditCaret_), dispTxt.size());
                            size_t s1 = std::min(std::max(wmEditAnchor_, wmEditCaret_), dispTxt.size());
                            DWRITE_HIT_TEST_METRICS htm[4]{};
                            UINT32 cnt = 0;
                            if (s1 > s0 && SUCCEEDED(wLayout->HitTestTextRange(static_cast<UINT32>(s0), static_cast<UINT32>(s1 - s0),
                                                                               trc.left, trc.top, htm, ARRAYSIZE(htm), &cnt)) && cnt > 0) {
                                ComPtr<ID2D1SolidColorBrush> selBr;
                                if (SUCCEEDED(rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.38f), &selBr))) {
                                    for (UINT32 k = 0; k < cnt; ++k) {
                                        rt_->FillRectangle(D2D1::RectF(htm[k].left, htm[k].top + 1.0f * dpi,
                                                                       htm[k].left + htm[k].width,
                                                                       htm[k].top + htm[k].height - 1.0f * dpi), selBr.Get());
                                    }
                                }
                            }
                        }
                        rt_->DrawTextLayout(D2D1::Point2F(trc.left, trc.top), wLayout.Get(), dotBr.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                        if (wmEditing_ && caretVisible_) {
                            float cxPos = 0.0f, cyPos = 0.0f;
                            DWRITE_HIT_TEST_METRICS chm{};
                            size_t vc = std::min(wmEditCaret_, wmEditBuf_.size()) + wmImeComp_.size();
                            if (dispTxt.empty()) {
                                cxPos = 1.0f * dpi;
                                cyPos = th * 0.2f;
                                chm.height = th * 0.6f;
                            } else {
                                wLayout->HitTestTextPosition(static_cast<UINT32>(vc), FALSE, &cxPos, &cyPos, &chm);
                            }
                            float x = std::clamp(trc.left + cxPos, trc.left + 1.0f * dpi, trc.right - 1.0f * dpi);
                            float y0 = trc.top + std::max(3.0f * dpi, cyPos);
                            float y1 = trc.top + std::min(th - 3.0f * dpi, cyPos + std::max(11.0f * dpi, chm.height));
                            rt_->DrawLine(D2D1::Point2F(x, y0), D2D1::Point2F(x, y1), boxBd.Get(), std::max(1.5f, 1.6f * dpi));
                        }
                    }
                }
            } else if (b.id == ActionId::TextFont) {
                ComPtr<ID2D1SolidColorBrush> boxBg, boxBd, arrowBr;
                rt_->CreateSolidColorBrush(hov ? D2D1::ColorF(0x334155, 0.98f) : D2D1::ColorF(0x0F172A, 0.60f), &boxBg);
                rt_->CreateSolidColorBrush(hov ? D2D1::ColorF(0x38BDF8, 0.95f) : D2D1::ColorF(0x64748B, 0.85f), &boxBd);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0xCBD5E1, 0.95f), &arrowBr);
                rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), boxBg.Get());
                rt_->DrawRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi), boxBd.Get(), 1.0f * dpi);

                const std::wstring& curFam = (activeTool_ == ToolType::Watermark) ? activeWmFontFamily_
                                           : (textEditing_ ? textFontFamily_
                                                           : (selIsText ? doc_.items()[selectedItem_].fontFamily : activeFontFamily_));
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
                DWRITE_FONT_WEIGHT fw = (b.id == ActionId::TextBold) ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_SEMI_BOLD;
                DWRITE_FONT_STYLE fs  = (b.id == ActionId::TextItalic) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL;
                float fsz = (b.id == ActionId::TextOutline) ? 12.0f * dpi : 13.5f * dpi;
                ComPtr<IDWriteTextFormat> tf = textFormatFor(L"Microsoft YaHei UI", fw, fs, fsz, L"zh-CN",
                                                            DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                if (tf) {
                    rt_->DrawTextW(lbl, static_cast<UINT32>(wcslen(lbl)), tf.Get(), b.rect, dotBr.Get());
                }
            } else if (b.id == ActionId::CustomColor) {
                drawCustomColorWheel(cx, cy, 7.2f * dpi, curCol, !isInPalette(curCol, kPalette));
            } else {
                ComPtr<ID2D1SolidColorBrush> cBr = brushFor(colorFromRGB(b.colorRgb));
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
            float curFs = (activeTool_ == ToolType::Watermark) ? activeWmFontSize_
                        : (textEditing_ ? textFontSize_
                                        : (selIsText ? doc_.items()[selectedItem_].fontSize : activeFontSize_));
            drawSlider(subSliderTrack_, subBarRect_, curFs, kMinFontSize, kMaxFontSize, subSlActive);
        } else if (subSliderIsZoom_) {
            const bool selIsMag = hasSel && doc_.items()[selectedItem_].type == ToolType::Magnifier;
            float curZ = selIsMag ? doc_.items()[selectedItem_].zoom : activeZoom_;
            drawSlider(subSliderTrack_, subBarRect_, curZ, kMinZoom, kMaxZoom, subSlActive, true);
        } else {
            float curSw = strokeWFor(activeTool_);
            if (hasSel) {
                const auto& it = doc_.items()[selectedItem_];
                if (it.type == ToolType::Mosaic || it.type == ToolType::Blur) curSw = it.maskStrength;
                else if (it.type != ToolType::Text) curSw = it.strokeWidth;
            }
            drawSlider(subSliderTrack_, subBarRect_, curSw, kMinStrokeW,
                       subSliderIsMask_ ? kMaxMaskStrength : kMaxStrokeW, subSlActive);
        }

        // 三级专属属性栏（文字描边条 或 距离设置条）
        if (outlineBarRect_.right > outlineBarRect_.left) {
            rt_->FillRoundedRectangle(D2D1::RoundedRect(outlineBarRect_, 7.0f * dpi, 7.0f * dpi), barBg.Get());
            rt_->DrawRoundedRectangle(D2D1::RoundedRect(outlineBarRect_, 7.0f * dpi, 7.0f * dpi), barBorder.Get(), 1.0f * dpi);

            if (thirdBarIsDist_) {
                const bool selIsDist = hasSel && doc_.items()[selectedItem_].type == ToolType::Distance;
                const DistanceUnit curUnit = selIsDist ? doc_.items()[selectedItem_].distUnit : activeDistUnit_;
                const int curDec = selIsDist ? doc_.items()[selectedItem_].distDecimals : activeDistDecimals_;
                const bool curHasVal = selIsDist ? doc_.items()[selectedItem_].distHasCustom : activeDistHasCustom_;
                const double curVal = selIsDist ? doc_.items()[selectedItem_].distCustomValue : activeDistCustomVal_;
                const bool isMoreUnit = (curUnit != DistanceUnit::Mm && curUnit != DistanceUnit::Cm &&
                                         curUnit != DistanceUnit::M  && curUnit != DistanceUnit::Km);
                static constexpr StrId kDecStrs[4] = {
                    StrId::DistDec0, StrId::DistDec1, StrId::DistDec2, StrId::DistDec3
                };

                ComPtr<ID2D1SolidColorBrush> boxBg, boxBd, arrowBr;
                rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.60f), &boxBg);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0x64748B, 0.85f), &boxBd);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0xCBD5E1, 0.95f), &arrowBr);

                for (size_t i = 0; i < outlineButtons_.size(); ++i) {
                    const auto& b = outlineButtons_[i];
                    const bool hov = (hoverBarIdx_ == 2 && hoverBtnIdx_ == static_cast<int>(i));
                    if (b.id == ActionId::DistCustom || b.id == ActionId::DistDecimals) {
                        const bool editingBarBox = (b.id == ActionId::DistCustom && distEditing_ && distEditInBar_);
                        const bool editingSyncBox = (b.id == ActionId::DistCustom && distEditing_ && !distEditInBar_);
                        ComPtr<ID2D1SolidColorBrush> editBoxBg, editBoxBd;
                        rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.92f), &editBoxBg);
                        rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 1.0f), &editBoxBd);
                        rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                                  editingBarBox ? editBoxBg.Get() : (hov ? hoverBg.Get() : boxBg.Get()));
                        rt_->DrawRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                                  (editingBarBox || editingSyncBox) ? editBoxBd.Get()
                                                  : ((hov || (b.id == ActionId::DistCustom && curHasVal)) ? ringBr.Get() : boxBd.Get()),
                                                  (editingBarBox ? 1.5f : 1.0f) * dpi);
                        std::wstring txt;
                        if (b.id == ActionId::DistCustom) {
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
                            D2D1_RECT_F trc = D2D1::RectF(b.rect.left + 4.0f * dpi, b.rect.top, b.rect.right - 4.0f * dpi, b.rect.bottom);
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
                                        if (SUCCEEDED(rt_->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.38f), &selBr))) {
                                            for (UINT32 k = 0; k < cnt; ++k) {
                                                rt_->FillRectangle(D2D1::RectF(htm[k].left, htm[k].top + 1.0f * dpi,
                                                                               htm[k].left + htm[k].width,
                                                                               htm[k].top + htm[k].height - 1.0f * dpi),
                                                                   selBr.Get());
                                            }
                                        }
                                    }
                                }
                                rt_->DrawTextLayout(D2D1::Point2F(trc.left, trc.top), eLayout.Get(), dotBr.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
                                if (caretVisible_) {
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
                                    float x = std::clamp(trc.left + cx, trc.left + 1.0f * dpi, trc.right - 1.0f * dpi);
                                    float y0 = trc.top + std::max(3.0f * dpi, cy);
                                    float y1 = trc.top + std::min(th - 3.0f * dpi, cy + std::max(11.0f * dpi, chm.height));
                                    rt_->DrawLine(D2D1::Point2F(x, y0), D2D1::Point2F(x, y1), editBoxBd.Get(), std::max(1.5f, 1.6f * dpi));
                                }
                            }
                        } else if (lblFmt) {
                            D2D1_RECT_F trc = (b.id == ActionId::DistDecimals)
                                ? D2D1::RectF(b.rect.left + 4.0f * dpi, b.rect.top, b.rect.right - 14.0f * dpi, b.rect.bottom)
                                : b.rect;
                            rt_->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), lblFmt.Get(), trc, dotBr.Get());
                        }
                        if (b.id == ActionId::DistDecimals) {
                            float ax = b.rect.right - 8.5f * dpi;
                            float ay = (b.rect.top + b.rect.bottom) * 0.5f - 1.5f * dpi;
                            ComPtr<ID2D1PathGeometry> tri;
                            ComPtr<ID2D1GeometrySink> sink;
                            if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                                sink->BeginFigure(D2D1::Point2F(ax - 3.0f * dpi, ay), D2D1_FIGURE_BEGIN_FILLED);
                                sink->AddLine(D2D1::Point2F(ax + 3.0f * dpi, ay));
                                sink->AddLine(D2D1::Point2F(ax, ay + 3.5f * dpi));
                                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                                sink->Close();
                                rt_->FillGeometry(tri.Get(), arrowBr.Get());
                            }
                        }
                    } else {
                        bool on = (b.id == ActionId::DistUnitMm   && curUnit == DistanceUnit::Mm) ||
                                  (b.id == ActionId::DistUnitCm   && curUnit == DistanceUnit::Cm) ||
                                  (b.id == ActionId::DistUnitM    && curUnit == DistanceUnit::M) ||
                                  (b.id == ActionId::DistUnitKm   && curUnit == DistanceUnit::Km) ||
                                  (b.id == ActionId::DistUnitMore && isMoreUnit);
                        rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                                  on ? activeBg.Get() : (hov ? hoverBg.Get() : boxBg.Get()));
                        rt_->DrawRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                                  on ? ringBr.Get() : boxBd.Get(), 0.9f * dpi);
                        const wchar_t* ulbl = (b.id == ActionId::DistUnitMm) ? L"mm"
                                            : (b.id == ActionId::DistUnitCm) ? L"cm"
                                            : (b.id == ActionId::DistUnitM)  ? L"m"
                                            : (b.id == ActionId::DistUnitKm) ? L"km"
                                            : (isMoreUnit ? distanceUnitLabel(curUnit) : L"⋮");
                        if (lblFmt) {
                            rt_->DrawTextW(ulbl, static_cast<UINT32>(wcslen(ulbl)), lblFmt.Get(), b.rect, dotBr.Get());
                        }
                    }
                }
            } else if (thirdBarIsAngle_) {
                const bool selIsAngle = hasSel && doc_.items()[selectedItem_].type == ToolType::Angle;
                const AngleRange curRange = selIsAngle ? doc_.items()[selectedItem_].angleRange : activeAngleRange_;
                const AngleUnit curUnit = selIsAngle ? doc_.items()[selectedItem_].angleUnit : activeAngleUnit_;
                const int curDec = selIsAngle ? doc_.items()[selectedItem_].angleDecimals : activeAngleDecimals_;
                static constexpr StrId kDecStrs[4] = {
                    StrId::DistDec0, StrId::DistDec1, StrId::DistDec2, StrId::DistDec3
                };

                ComPtr<ID2D1SolidColorBrush> boxBg, boxBd, arrowBr;
                rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.60f), &boxBg);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0x64748B, 0.85f), &boxBd);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0xCBD5E1, 0.95f), &arrowBr);

                for (size_t i = 0; i < outlineButtons_.size(); ++i) {
                    const auto& b = outlineButtons_[i];
                    const bool hov = (hoverBarIdx_ == 2 && hoverBtnIdx_ == static_cast<int>(i));
                    if (b.id == ActionId::AngleDecimals) {
                        rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                                  hov ? hoverBg.Get() : boxBg.Get());
                        rt_->DrawRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                                  hov ? ringBr.Get() : boxBd.Get(), 1.0f * dpi);
                        std::wstring txt = tr(kDecStrs[std::clamp(curDec, 0, 3)]);
                        if (lblFmt) {
                            D2D1_RECT_F trc = D2D1::RectF(b.rect.left + 4.0f * dpi, b.rect.top, b.rect.right - 14.0f * dpi, b.rect.bottom);
                            rt_->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), lblFmt.Get(), trc, dotBr.Get());
                        }
                        float ax = b.rect.right - 8.5f * dpi;
                        float ay = (b.rect.top + b.rect.bottom) * 0.5f - 1.5f * dpi;
                        ComPtr<ID2D1PathGeometry> tri;
                        ComPtr<ID2D1GeometrySink> sink;
                        if (SUCCEEDED(gfx().d2d->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                            sink->BeginFigure(D2D1::Point2F(ax - 3.0f * dpi, ay), D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddLine(D2D1::Point2F(ax + 3.0f * dpi, ay));
                            sink->AddLine(D2D1::Point2F(ax, ay + 3.5f * dpi));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                            sink->Close();
                            rt_->FillGeometry(tri.Get(), arrowBr.Get());
                        }
                    } else {
                        bool on = (b.id == ActionId::Angle360 && curRange == AngleRange::Deg360) ||
                                  (b.id == ActionId::Angle180 && curRange == AngleRange::Deg180) ||
                                  (b.id == ActionId::AngleDeg && curUnit == AngleUnit::Degree) ||
                                  (b.id == ActionId::AngleRad && curUnit == AngleUnit::Radian);
                        rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                                  on ? activeBg.Get() : (hov ? hoverBg.Get() : boxBg.Get()));
                        rt_->DrawRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                                  on ? ringBr.Get() : boxBd.Get(), 0.9f * dpi);
                        const wchar_t* albl = (b.id == ActionId::Angle360) ? L"360°"
                                            : (b.id == ActionId::Angle180) ? L"180°"
                                            : (b.id == ActionId::AngleDeg) ? L"°"
                                                                           : L"rad";
                        if (lblFmt) {
                            rt_->DrawTextW(albl, static_cast<UINT32>(wcslen(albl)), lblFmt.Get(), b.rect, dotBr.Get());
                        }
                    }
                }
            } else if (thirdBarIsWm_) {
                auto drawWmSlider = [&](const wchar_t* tag, const D2D1_RECT_F& track, float val, float mn, float mx,
                                        bool active, const wchar_t* fmtSuffix) {
                    if (lblFmt) {
                        D2D1_RECT_F lr = D2D1::RectF(track.left - 34.0f * dpi, outlineBarRect_.top,
                                                     track.left - 4.0f * dpi, outlineBarRect_.bottom);
                        rt_->DrawTextW(tag, static_cast<UINT32>(wcslen(tag)), lblFmt.Get(), lr, dotBr.Get());
                    }
                    float clamped = std::clamp(val, mn, mx);
                    float ratio = (clamped - mn) / (mx - mn);
                    float thumbX = track.left + (track.right - track.left) * ratio;
                    float midY = (track.top + track.bottom) * 0.5f;
                    float trR = (track.bottom - track.top) * 0.5f;
                    ComPtr<ID2D1SolidColorBrush> railBr  = brushFor(D2D1::ColorF(0x475569, 0.95f));
                    ComPtr<ID2D1SolidColorBrush> fillBr  = brushFor(D2D1::ColorF(0x22C55E, 0.98f));
                    ComPtr<ID2D1SolidColorBrush> thumbBr = brushFor(D2D1::ColorF(0xF8FAFC, 1.0f));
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
                    wchar_t vbuf[24]{};
                    swprintf_s(vbuf, L"%d%s", static_cast<int>(std::lround(clamped)), fmtSuffix);
                    if (lblFmt) {
                        D2D1_RECT_F vr = D2D1::RectF(track.right + 6.0f * dpi, outlineBarRect_.top,
                                                     track.right + 42.0f * dpi, outlineBarRect_.bottom);
                        rt_->DrawTextW(vbuf, static_cast<UINT32>(wcslen(vbuf)), lblFmt.Get(), vr, dotBr.Get());
                    }
                };
                drawWmSlider(tr(StrId::LblAngle), wmAngleTrack_, activeWmAngle_, -180.0f, 180.0f,
                             draggingSlider_ == ActiveSlider::WmAngle || hoverSlider_ == ActiveSlider::WmAngle, L"°");
                drawWmSlider(tr(StrId::LblOpacity), wmOpacityTrack_, activeWmOpacity_ * 100.0f, 5.0f, 100.0f,
                             draggingSlider_ == ActiveSlider::WmOpacity || hoverSlider_ == ActiveSlider::WmOpacity, L"%");

                ComPtr<ID2D1SolidColorBrush> boxBg, boxBd, clrFg;
                rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.60f), &boxBg);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0x64748B, 0.85f), &boxBd);
                rt_->CreateSolidColorBrush(D2D1::ColorF(0xFCA5A5, 1.0f), &clrFg);
                for (size_t i = 0; i < outlineButtons_.size(); ++i) {
                    const auto& b = outlineButtons_[i];
                    if (b.id != ActionId::WatermarkClear) continue;
                    const bool hov = (hoverBarIdx_ == 2 && hoverBtnIdx_ == static_cast<int>(i));
                    rt_->FillRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                              hov ? hoverBg.Get() : boxBg.Get());
                    rt_->DrawRoundedRectangle(D2D1::RoundedRect(b.rect, 4.0f * dpi, 4.0f * dpi),
                                              hov ? ringBr.Get() : boxBd.Get(), 1.0f * dpi);
                    const wchar_t* cl = tr(StrId::WatermarkClear);
                    ComPtr<IDWriteTextFormat> clrFmt;
                    if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                                 11.5f * dpi, L"zh-CN", &clrFmt))) {
                        clrFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                        clrFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                        clrFmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                        rt_->DrawTextW(cl, static_cast<UINT32>(wcslen(cl)), clrFmt.Get(), b.rect, clrFg.Get());
                    }
                }
            } else {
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
                        ComPtr<ID2D1SolidColorBrush> cBr = brushFor(colorFromRGB(b.colorRgb));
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

    // 暗色遮罩挖空选区（已合并模式直接铺满暗色底再把合并图亮堂堂浮在上方）
    ComPtr<ID2D1SolidColorBrush> maskBr = brushFor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.45f));
    const bool useMultiRender = hasSelection_ && !mergedMode_ && (selRegion_.isMulti() || addingRegion_);
    ComPtr<ID2D1PathGeometry> activeUnionGeo;
    if (mergedMode_) {
        rt_->FillRectangle(D2D1::RectF(0, 0, W, H), maskBr.Get());
        if (ensureMergedBitmap()) {
            D2D1_RECT_F dstR = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                           (float)selRect_.right, (float)selRect_.bottom);
            rt_->DrawBitmap(mergedBmp_.Get(), dstR, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        }
    } else if (useMultiRender) {
        const RECT* previewPtr = nullptr;
        if (addingRegion_ && dragMode_ == DragMode::AddRegion &&
            hasAddPreview_ && rectW(addPreviewRect_) > 0 && rectH(addPreviewRect_) > 0) {
            previewPtr = &addPreviewRect_;
        }
        activeUnionGeo = selRegion_.buildUnionGeometry(gfx().d2d.Get(), previewPtr);
        if (auto outMask = SelectionRegion::buildOutsideMaskGeometry(gfx().d2d.Get(), W, H, activeUnionGeo.Get())) {
            rt_->FillGeometry(outMask.Get(), maskBr.Get());
        } else {
            rt_->FillRectangle(D2D1::RectF(0, 0, W, H), maskBr.Get());
        }
    } else {
        D2D1_RECT_F holeF{};
        if (hasSelection_) {
            holeF = D2D1::RectF((float)selRect_.left, (float)selRect_.top, (float)selRect_.right, (float)selRect_.bottom);
        } else if (hasHoverWin_) {
            holeF = hasAnimHover_ ? animHoverRect_
                                  : D2D1::RectF((float)hoverWinRect_.left, (float)hoverWinRect_.top,
                                                (float)hoverWinRect_.right, (float)hoverWinRect_.bottom);
        }
        if (holeF.right > holeF.left && holeF.bottom > holeF.top) {
            rt_->FillRectangle(D2D1::RectF(0, 0, W, holeF.top), maskBr.Get());
            rt_->FillRectangle(D2D1::RectF(0, holeF.bottom, W, H), maskBr.Get());
            rt_->FillRectangle(D2D1::RectF(0, holeF.top, holeF.left, holeF.bottom), maskBr.Get());
            rt_->FillRectangle(D2D1::RectF(holeF.right, holeF.top, W, holeF.bottom), maskBr.Get());
        } else {
            rt_->FillRectangle(D2D1::RectF(0, 0, W, H), maskBr.Get());
        }
    }

    // 裁剪在选区内绘制全部矢量图元（多选区与已合并异形图均使用并集几何裁剪层，水印与标注严丝合缝裁剪在有效区域内）
    if (hasSelection_ && rectW(selRect_) > 0 && rectH(selRect_) > 0) {
        D2D1_RECT_F clip = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                       (float)selRect_.right, (float)selRect_.bottom);
        ComPtr<ID2D1Layer> regionLayer;
        bool pushedRegionLayer = false;
        if (mergedMode_ && mergedHasAlpha_ && !mergedLocalRegion_.empty()) {
            if (auto localGeo = mergedLocalRegion_.buildUnionGeometry(gfx().d2d.Get())) {
                ComPtr<ID2D1TransformedGeometry> scrGeo;
                if (SUCCEEDED(gfx().d2d->CreateTransformedGeometry(
                        localGeo.Get(),
                        D2D1::Matrix3x2F::Translation(static_cast<float>(selRect_.left), static_cast<float>(selRect_.top)),
                        &scrGeo)) && scrGeo &&
                    SUCCEEDED(rt_->CreateLayer(nullptr, &regionLayer)) && regionLayer) {
                    rt_->PushLayer(D2D1::LayerParameters(clip, scrGeo.Get(), D2D1_ANTIALIAS_MODE_ALIASED), regionLayer.Get());
                    pushedRegionLayer = true;
                }
            }
        } else if (!mergedMode_ && selRegion_.isMulti()) {
            auto clipGeo = addingRegion_ ? selRegion_.buildUnionGeometry(gfx().d2d.Get()) : activeUnionGeo;
            if (clipGeo && SUCCEEDED(rt_->CreateLayer(nullptr, &regionLayer)) && regionLayer) {
                rt_->PushLayer(D2D1::LayerParameters(clip, clipGeo.Get(), D2D1_ANTIALIAS_MODE_ALIASED), regionLayer.Get());
                pushedRegionLayer = true;
            }
        }
        if (!pushedRegionLayer) {
            rt_->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        }

        auto drawItemOnActiveCanvas = [&](const Annotation& it, bool highlight) {
            if (!mergedMode_) {
                AnnotationDocument::drawItem(rt_.Get(), screenImg_, it, highlight, D2D1::Point2F(0, 0));
                return;
            }
            const float ox = static_cast<float>(selRect_.left);
            const float oy = static_cast<float>(selRect_.top);
            Annotation shifted = it;
            shifted.start.x -= ox; shifted.start.y -= oy;
            shifted.end.x   -= ox; shifted.end.y   -= oy;
            shifted.angleEnd.x -= ox; shifted.angleEnd.y -= oy;
            shifted.arrowMid.x -= ox; shifted.arrowMid.y -= oy;
            for (auto& pt : shifted.points) { pt.x -= ox; pt.y -= oy; }
            if (hasImage(shifted.erasePatch)) OffsetRect(&shifted.eraseRect, -selRect_.left, -selRect_.top);
            D2D1_MATRIX_3X2_F oldXf{};
            rt_->GetTransform(&oldXf);
            rt_->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy) * oldXf);
            AnnotationDocument::drawItem(rt_.Get(), mergedImg_, shifted, highlight, D2D1::Point2F(0, 0));
            rt_->SetTransform(oldXf);
        };
        for (int i = 0; i < static_cast<int>(doc_.items().size()); ++i) {
            if (textEditing_ && i == editingTextIdx_) continue; // 正在编辑的原文字由直绘编辑器呈现
            const auto& item = doc_.items()[i];
            if (item.type == ToolType::Watermark) {
                if (selRegion_.isMulti()) {
                    // 按紧凑合并后的最终画布坐标系逐块预览水印，与合并导出/钉图像素级一致
                    auto plan = selRegion_.buildCompactionPlan(RECT{ 0, 0, screenImg_.width, screenImg_.height }, 0);
                    D2D1_RECT_F wmCompactRc = D2D1::RectF(0.0f, 0.0f,
                                                          static_cast<float>(std::max(1, plan.outputWidth)),
                                                          static_cast<float>(std::max(1, plan.outputHeight)));
                    D2D1_MATRIX_3X2_F oldXf{};
                    rt_->GetTransform(&oldXf);
                    for (const auto& tile : plan.tiles) {
                        D2D1_RECT_F tileScr = D2D1::RectF(
                            static_cast<float>(plan.sourceBounds.left + tile.srcLocal.left),
                            static_cast<float>(plan.sourceBounds.top  + tile.srcLocal.top),
                            static_cast<float>(plan.sourceBounds.left + tile.srcLocal.right),
                            static_cast<float>(plan.sourceBounds.top  + tile.srcLocal.bottom));
                        rt_->PushAxisAlignedClip(tileScr, D2D1_ANTIALIAS_MODE_ALIASED);
                        float shiftX = tileScr.left - static_cast<float>(tile.dstPos.x);
                        float shiftY = tileScr.top  - static_cast<float>(tile.dstPos.y);
                        rt_->SetTransform(D2D1::Matrix3x2F::Translation(shiftX, shiftY) * oldXf);
                        AnnotationDocument::drawWatermarkTiled(
                            rt_.Get(), wmCompactRc, item.text, item.fontFamily, item.fontSize,
                            item.colorRgb, item.watermarkAngle, item.watermarkOpacity, 1.0f);
                        rt_->SetTransform(oldXf);
                        rt_->PopAxisAlignedClip();
                    }
                } else {
                    AnnotationDocument::drawWatermarkTiled(
                        rt_.Get(), clip, item.text, item.fontFamily, item.fontSize,
                        item.colorRgb, item.watermarkAngle, item.watermarkOpacity, 1.0f);
                }
                continue;
            }
            if (distEditing_ && i == distEditIdx_ && item.type == ToolType::Distance) {
                AnnotationDocument::DistanceInlineEditDraw ed;
                const bool showBuf = (!distEditInBar_ || !distEditBuf_.empty());
                if (showBuf) {
                    ed.editBuf = &distEditBuf_;
                    ed.anchorPos = distEditInBar_ ? distEditCaret_ : distEditAnchor_;
                    ed.caretPos = distEditCaret_;
                    ed.showFrame = !distEditInBar_;
                    ed.caretVisible = !distEditInBar_ && caretVisible_;
                }
                AnnotationDocument::drawDistanceMeasure(
                    rt_.Get(), item.start, item.end, item.colorRgb, item.strokeWidth,
                    item.distUnit, item.distDecimals,
                    showBuf ? true : false, item.distCustomValue, 1.0f,
                    showBuf ? &ed : nullptr);
                continue;
            }
            bool highlight = (i == selectedItem_);
            drawItemOnActiveCanvas(item, highlight);
        }
        if (hasDraft_) {
            if (draftItem_.type == ToolType::Angle) {
                AnnotationDocument::drawAngleMeasure(
                    rt_.Get(), draftItem_.start, draftItem_.end, draftItem_.angleEnd,
                    angleWaitingSecondArm_, draftItem_.colorRgb, draftItem_.strokeWidth,
                    draftItem_.angleRange, draftItem_.angleUnit, draftItem_.angleDecimals, 1.0f);
            } else {
                drawItemOnActiveCanvas(draftItem_, false);
            }
        }
        if (textEditing_) {
            drawActiveTextEdit(dpi);
        }
        // 马赛克/模糊/橡皮擦涂抹模式：在选区内实时绘制圆形笔刷预览圈
        if ((activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur || activeTool_ == ToolType::SmartErase) && maskBrushMode_ &&
            !textEditing_ && !addingRegion_ && hoverBtnIdx_ < 0 && hoverSlider_ == ActiveSlider::None &&
            pointInSelection(lastMousePt_)) {
            float r = maskBrushDiameter(strokeWFor(activeTool_)) * 0.5f;
            D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F((float)lastMousePt_.x, (float)lastMousePt_.y), r, r);
            ComPtr<ID2D1SolidColorBrush> outerBr, innerBr;
            if (SUCCEEDED(rt_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.60f), &outerBr)) &&
                SUCCEEDED(rt_->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f), &innerBr))) {
                rt_->DrawEllipse(el, outerBr.Get(), 2.4f * dpi);
                rt_->DrawEllipse(el, innerBr.Get(), 1.2f * dpi);
            }
        }
        if (pushedRegionLayer) rt_->PopLayer();
        else rt_->PopAxisAlignedClip();
    }

    // 原图沉浸式 OCR / 翻译覆盖层（仅屏幕实时叠加，绝不烧录进复制/保存/贴图导出）
    if (hasSelection_ && ocrOverlay_.active() && rectW(selRect_) > 0 && rectH(selRect_) > 0) {
        D2D1_RECT_F selF = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                       (float)selRect_.right, (float)selRect_.bottom);
        ocrOverlay_.render(rt_.Get(), selF, dpi);
        drawOrigPreview(dpi);
    }

    if ((ocrBusy_ || translateBusy_) && hasSelection_) {
        float cx = (selRect_.left + selRect_.right) * 0.5f;
        float cy = (selRect_.top + selRect_.bottom) * 0.5f;
        float bw = 182.0f * dpi, bh = 34.0f * dpi;
        D2D1_RECT_F br = D2D1::RectF(cx - bw * 0.5f, cy - bh * 0.5f, cx + bw * 0.5f, cy + bh * 0.5f);
        ComPtr<ID2D1SolidColorBrush> bg = brushFor(D2D1::ColorF(0x0F172A, 0.90f));
        ComPtr<ID2D1SolidColorBrush> fg = brushFor(D2D1::ColorF(0x38BDF8, 1.0f));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(br, 8.0f * dpi, 8.0f * dpi), bg.Get());
        ComPtr<IDWriteTextFormat> fmt = textFormatFor(L"Microsoft YaHei UI", DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                      DWRITE_FONT_STYLE_NORMAL, 13.0f * dpi, L"zh-CN",
                                                      DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        if (fmt) {
            const bool isOnlineTrans = (getActiveAppSettings().translateProvider != TranslateOffline);
            const wchar_t* msg = translateBusy_
                ? (isOnlineTrans ? tr(StrId::StatusTransOnlineRunning) : tr(StrId::StatusTransBusy))
                : tr(StrId::StatusOcrBusy);
            rt_->DrawTextW(msg, static_cast<UINT32>(wcslen(msg)), fmt.Get(), br, fg.Get());
        }
    }

    drawSelectionChrome(dpi);
    drawToolbar(dpi);
    drawMagnifier(dpi);

    // 短暂 Toast 提示（如已复制色值、翻译自动切侧边栏）
    if (!toastText_.empty() && GetTickCount64() < toastUntil_) {
        RECT mon = getMonitorRectForPoint(screenPt, virtualBounds_);
        float tw = 210.0f * dpi, th = 32.0f * dpi;
        ComPtr<IDWriteTextFormat> fmt;
        if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                     DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                     13.0f * dpi, L"zh-CN", &fmt))) {
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            ComPtr<IDWriteTextLayout> tl;
            if (SUCCEEDED(gfx().dwrite->CreateTextLayout(toastText_.c_str(), static_cast<UINT32>(toastText_.size()),
                                                         fmt.Get(), 900.0f * dpi, th, &tl))) {
                DWRITE_TEXT_METRICS tm{};
                tl->GetMetrics(&tm);
                tw = std::max(tw, tm.widthIncludingTrailingWhitespace + 28.0f * dpi);
            }
            float tx = (mon.left + mon.right - tw) * 0.5f;
            float ty = mon.top + 36.0f * dpi;
            ComPtr<ID2D1SolidColorBrush> bg = brushFor(D2D1::ColorF(0x0F172A, 0.92f));
            ComPtr<ID2D1SolidColorBrush> fg = brushFor(D2D1::ColorF(0x4ADE80, 1.0f));
            D2D1_RECT_F tr = D2D1::RectF(tx, ty, tx + tw, ty + th);
            rt_->FillRoundedRectangle(D2D1::RoundedRect(tr, 8.0f * dpi, 8.0f * dpi), bg.Get());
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

D2D1_RECT_F OverlayWindow::activeTextLocalRect() const {
    // 与 AnnotationDocument::drawItem(Text) 的旋转框使用同一套文字尺寸，保证双击进入/退出编辑不跳动
    auto sz = AnnotationDocument::textBoundsFor(textBuf_, textFontSize_, textBold_,
                                                textItalic_, textFontFamily_);
    return D2D1::RectF(textPos_.x, textPos_.y, textPos_.x + sz.width, textPos_.y + sz.height);
}

D2D1_POINT_2F OverlayWindow::activeTextLocalPoint(D2D1_POINT_2F worldPt) const {
    return toLocalPoint(worldPt, rectCenterF(activeTextLocalRect()), textEditAngle_);
}

D2D1_POINT_2F OverlayWindow::activeTextWorldPoint(D2D1_POINT_2F localPt) const {
    return toWorldPoint(localPt, rectCenterF(activeTextLocalRect()), textEditAngle_);
}

size_t OverlayWindow::hitTestActiveTextPos(POINT pt) const {
    // 旋转编辑态：先把世界坐标点逆旋转回文字局部坐标系再命中字符
    if (textEditAngle_ != 0.0f) {
        D2D1_POINT_2F q = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)));
        pt = POINT{ static_cast<LONG>(std::lround(q.x)), static_cast<LONG>(std::lround(q.y)) };
    }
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

    // 系统 caret / IME 窗口使用屏幕坐标，不随 D2D transform 旋转，需把局部光标点转成世界坐标
    D2D1_POINT_2F caretW = activeTextWorldPoint(caret);
    int cx = static_cast<int>(std::lround(caretW.x));
    int cy = static_cast<int>(std::lround(caretW.y));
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
        // 候选条位于光标「局部下方」，同样要跟随文字旋转
        D2D1_POINT_2F candW = activeTextWorldPoint(D2D1::Point2F(caret.x, caret.y + static_cast<float>(ilh)));
        cand.ptCurrentPos = POINT{ static_cast<LONG>(std::lround(candW.x)), static_cast<LONG>(std::lround(candW.y)) };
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

    // 编辑框 / 文字 / 选区高亮 / 光标 / 右下缩放手柄整体跟随文字旋转（离开作用域自动恢复 transform）
    ScopedRotation xf(rt_.Get(), textEditAngle_, rectCenterF(activeTextLocalRect()));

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
        textEditAngle_ = a.textAngle;   // 双击已有文字：编辑态沿用其旋转角
        textCaret_ = textBuf_.size();
        textAnchor_ = textCaret_;
    } else {
        textBuf_.clear();
        textCaret_ = 0;
        textAnchor_ = 0;
        textEditAngle_ = 0.0f;   // 新建文字默认水平
        textFontSize_ = activeFontSize_;
        textFontFamily_ = activeFontFamily_;
        textColor_ = colorFor(ToolType::Text);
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
                item.textAngle = textEditAngle_;   // 编辑期间保持的角度写回
                selectedItem_ = -1;
                hoverItem_ = -1;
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
            a.textAngle = textEditAngle_;
            a.text = std::move(textBuf_);
            doc_.add(std::move(a));
            selectedItem_ = -1;
            hoverItem_ = -1;
        }
    }
    textBuf_.clear();
    editingTextIdx_ = -1;
    if (hwnd_) {
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void OverlayWindow::beginDistEdit(int itemIdx, bool inBar) {
    commitTextEdit(true);
    if (distEditing_) {
        commitDistEdit(true);
    }
    if (itemIdx >= 0 && itemIdx < static_cast<int>(doc_.items().size()) &&
        doc_.items()[itemIdx].type == ToolType::Distance) {
        selectedItem_ = itemIdx;
        distEditIdx_ = itemIdx;
        const auto& item = doc_.items()[itemIdx];
        if (item.distHasCustom) {
            distEditBuf_ = formatDistanceShortNumber(item.distCustomValue);
        } else {
            float len = std::hypot(item.end.x - item.start.x, item.end.y - item.start.y);
            distEditBuf_ = formatDistanceNumber(len, item.distUnit, item.distDecimals, false, 0.0);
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
    caretVisible_ = true;
    if (hwnd_) {
        SetTimer(hwnd_, kTimerCaret, 530, nullptr);
        SetFocus(hwnd_);
        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void OverlayWindow::commitDistEdit(bool apply) {
    if (!distEditing_) return;
    if (apply) {
        bool nextHas = false;
        double nextVal = 0.0;
        if (parseDistanceCustomInput(distEditBuf_, nextHas, nextVal)) {
            if (distEditIdx_ >= 0 && distEditIdx_ < static_cast<int>(doc_.items().size()) &&
                doc_.items()[distEditIdx_].type == ToolType::Distance) {
                const auto& cur = doc_.items()[distEditIdx_];
                if (cur.distHasCustom != nextHas || (nextHas && std::fabs(cur.distCustomValue - nextVal) > 1e-9)) {
                    doc_.pushUndoSnapshot();
                    doc_.itemsMut()[distEditIdx_].distHasCustom = nextHas;
                    doc_.itemsMut()[distEditIdx_].distCustomValue = nextVal;
                }
            } else {
                activeDistHasCustom_ = nextHas;
                activeDistCustomVal_ = nextVal;
            }
        }
    }
    if (distEditSelecting_) {
        distEditSelecting_ = false;
        ReleaseCapture();
    }
    distEditing_ = false;
    distEditInBar_ = false;
    distEditIdx_ = -1;
    distEditBuf_.clear();
    distEditCaret_ = 0;
    distEditAnchor_ = 0;
    if (hwnd_) {
        if (!textEditing_) KillTimer(hwnd_, kTimerCaret);
        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool OverlayWindow::deleteDistSelection() {
    size_t a = std::min(distEditAnchor_, distEditCaret_);
    size_t b = std::max(distEditAnchor_, distEditCaret_);
    if (b > a && b <= distEditBuf_.size()) {
        distEditBuf_.erase(a, b - a);
        distEditAnchor_ = distEditCaret_ = a;
        return true;
    }
    return false;
}

bool OverlayWindow::handleDistEditKey(WPARAM wp, bool ctrl, bool shift) {
    if (!distEditing_) return false;
    auto resetBlink = [&]() {
        caretVisible_ = true;
        if (hwnd_) {
            SetTimer(hwnd_, kTimerCaret, 530, nullptr);
            InvalidateRect(hwnd_, nullptr, FALSE);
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
        resetBlink();
        return true;
    }
    if (ctrl && (wp == 'C' || wp == 'X')) {
        size_t a = std::min(distEditAnchor_, distEditCaret_);
        size_t b = std::max(distEditAnchor_, distEditCaret_);
        if (b > a && b <= distEditBuf_.size()) {
            copyTextToClipboard(hwnd_, distEditBuf_.substr(a, b - a));
            if (wp == 'X') {
                deleteDistSelection();
                resetBlink();
            }
        }
        return true;
    }
    if (ctrl && wp == 'V') {
        if (OpenClipboard(hwnd_)) {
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
        resetBlink();
        return true;
    }
    if (wp == VK_BACK) {
        if (!deleteDistSelection() && distEditCaret_ > 0 && !distEditBuf_.empty()) {
            distEditBuf_.erase(distEditCaret_ - 1, 1);
            --distEditCaret_;
            distEditAnchor_ = distEditCaret_;
        }
        resetBlink();
        return true;
    }
    if (wp == VK_DELETE) {
        if (!deleteDistSelection() && distEditCaret_ < distEditBuf_.size()) {
            distEditBuf_.erase(distEditCaret_, 1);
        }
        resetBlink();
        return true;
    }
    if (wp == VK_LEFT) {
        if (!shift && distEditAnchor_ != distEditCaret_) {
            distEditCaret_ = distEditAnchor_ = std::min(distEditAnchor_, distEditCaret_);
        } else if (distEditCaret_ > 0) {
            --distEditCaret_;
            if (!shift) distEditAnchor_ = distEditCaret_;
        }
        resetBlink();
        return true;
    }
    if (wp == VK_RIGHT) {
        if (!shift && distEditAnchor_ != distEditCaret_) {
            distEditCaret_ = distEditAnchor_ = std::max(distEditAnchor_, distEditCaret_);
        } else if (distEditCaret_ < distEditBuf_.size()) {
            ++distEditCaret_;
            if (!shift) distEditAnchor_ = distEditCaret_;
        }
        resetBlink();
        return true;
    }
    if (wp == VK_HOME) {
        distEditCaret_ = 0;
        if (!shift) distEditAnchor_ = distEditCaret_;
        resetBlink();
        return true;
    }
    if (wp == VK_END) {
        distEditCaret_ = distEditBuf_.size();
        if (!shift) distEditAnchor_ = distEditCaret_;
        resetBlink();
        return true;
    }
    return true;
}

bool OverlayWindow::handleDistEditChar(wchar_t ch) {
    if (!distEditing_) return false;
    if (ch == L'\r' || ch == L'\n') {
        commitDistEdit(true);
        return true;
    }
    if (ch == L'\b' || ch < 0x20) return true;
    // 兼容中文全角数字与句点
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
    caretVisible_ = true;
    if (hwnd_) {
        SetTimer(hwnd_, kTimerCaret, 530, nullptr);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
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
    // 1A 一并解耦：有选中图元时滑块只改选中项，无选中时才写当前工具默认值
    const bool hasSel = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()));

    if (subSliderIsFont_) {
        float val = std::clamp(std::round(kMinFontSize + t * (kMaxFontSize - kMinFontSize)), kMinFontSize, kMaxFontSize);
        if (activeTool_ == ToolType::Watermark) {
            activeWmFontSize_ = val;
            int wi = ensureWatermarkItem(false);
            if (wi >= 0) {
                if (!sliderUndoPushed_) { doc_.pushUndoSnapshot(); sliderUndoPushed_ = true; }
                doc_.itemsMut()[wi].fontSize = val;
            }
            return;
        }
        if (!hasSel) activeFontSize_ = val;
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
        if (!hasSel) activeZoom_ = val;
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Magnifier) {
            if (!sliderUndoPushed_) {
                doc_.pushUndoSnapshot();
                sliderUndoPushed_ = true;
            }
            doc_.itemsMut()[selectedItem_].zoom = val;
        }
    } else {
        const float maxSw = subSliderIsMask_ ? kMaxMaskStrength : kMaxStrokeW;
        float val = std::clamp(std::round(kMinStrokeW + t * (maxSw - kMinStrokeW)), kMinStrokeW, maxSw);
        if (!hasSel) strokeWFor(activeTool_) = val;
        if (angleWaitingSecondArm_ && hasDraft_ && draftItem_.type == ToolType::Angle) {
            draftItem_.strokeWidth = val;
        }
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type != ToolType::Text) {
            if (!sliderUndoPushed_) {
                doc_.pushUndoSnapshot();
                sliderUndoPushed_ = true;
            }
            auto& it = doc_.itemsMut()[selectedItem_];
            if (it.type == ToolType::Mosaic || it.type == ToolType::Blur) it.maskStrength = val;
            else it.strokeWidth = val;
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

int OverlayWindow::findWatermarkItem() const {
    for (int i = 0; i < static_cast<int>(doc_.items().size()); ++i) {
        if (doc_.items()[i].type == ToolType::Watermark) return i;
    }
    return -1;
}

int OverlayWindow::ensureWatermarkItem(bool pushUndo) {
    int idx = findWatermarkItem();
    if (idx >= 0) return idx;
    if (pushUndo) doc_.pushUndoSnapshot();
    Annotation a;
    a.type = ToolType::Watermark;
    a.text = activeWmText_.empty() ? L"YGShot" : activeWmText_;
    a.colorRgb = activeWmColor_;
    a.fontFamily = activeWmFontFamily_;
    a.fontSize = activeWmFontSize_;
    a.watermarkAngle = activeWmAngle_;
    a.watermarkOpacity = activeWmOpacity_;
    return doc_.add(std::move(a));
}

void OverlayWindow::syncWatermarkToDoc() {
    int idx = findWatermarkItem();
    if (idx < 0) return;
    auto& a = doc_.itemsMut()[idx];
    a.text = activeWmText_;
    a.colorRgb = activeWmColor_;
    a.fontFamily = activeWmFontFamily_;
    a.fontSize = activeWmFontSize_;
    a.watermarkAngle = activeWmAngle_;
    a.watermarkOpacity = activeWmOpacity_;
}

void OverlayWindow::applyWmAngleFromX(float x) {
    float span = wmAngleTrack_.right - wmAngleTrack_.left;
    if (span <= 1.0f) return;
    float t = std::clamp((x - wmAngleTrack_.left) / span, 0.0f, 1.0f);
    float val = std::clamp(std::round(-180.0f + t * 360.0f), -180.0f, 180.0f);
    activeWmAngle_ = val;
    int wi = ensureWatermarkItem(false);
    if (wi >= 0) {
        if (!sliderUndoPushed_) { doc_.pushUndoSnapshot(); sliderUndoPushed_ = true; }
        doc_.itemsMut()[wi].watermarkAngle = val;
    }
}

void OverlayWindow::applyWmOpacityFromX(float x) {
    float span = wmOpacityTrack_.right - wmOpacityTrack_.left;
    if (span <= 1.0f) return;
    float t = std::clamp((x - wmOpacityTrack_.left) / span, 0.0f, 1.0f);
    float pct = std::clamp(std::round(5.0f + t * 95.0f), 5.0f, 100.0f);
    activeWmOpacity_ = pct / 100.0f;
    int wi = ensureWatermarkItem(false);
    if (wi >= 0) {
        if (!sliderUndoPushed_) { doc_.pushUndoSnapshot(); sliderUndoPushed_ = true; }
        doc_.itemsMut()[wi].watermarkOpacity = activeWmOpacity_;
    }
}

void OverlayWindow::beginWmTextEdit() {
    commitTextEdit(true);
    commitDistEdit(true);
    if (wmEditing_) return;
    wmEditing_ = true;
    wmPrevText_ = activeWmText_;
    wmEditBuf_ = activeWmText_;
    wmImeComp_.clear();
    wmEditAnchor_ = 0;
    wmEditCaret_ = wmEditBuf_.size();
    caretVisible_ = true;
    if (hwnd_) {
        if (savedImc_) ImmAssociateContext(hwnd_, savedImc_);
        for (const auto& b : subButtons_) {
            if (b.id == ActionId::WatermarkText) {
                if (HIMC himc = ImmGetContext(hwnd_)) {
                    COMPOSITIONFORM cf{};
                    cf.dwStyle = CFS_POINT;
                    cf.ptCurrentPos = POINT{ static_cast<LONG>(b.rect.left + 6.0f), static_cast<LONG>(b.rect.bottom + 2.0f) };
                    ImmSetCompositionWindow(himc, &cf);
                    ImmReleaseContext(hwnd_, himc);
                }
                break;
            }
        }
        SetTimer(hwnd_, kTimerCaret, 530, nullptr);
        SetFocus(hwnd_);
        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void OverlayWindow::commitWmTextEdit(bool apply) {
    if (!wmEditing_) return;
    if (apply) {
        if (wmEditBuf_ != wmPrevText_) {
            int wi = findWatermarkItem();
            if (wi >= 0) {
                // 先恢复旧值压入撤销栈，再写新值，确保 Ctrl+Z 完整撤回
                doc_.itemsMut()[wi].text = wmPrevText_;
                doc_.pushUndoSnapshot();
                doc_.itemsMut()[wi].text = wmEditBuf_;
            }
            activeWmText_ = wmEditBuf_;
        }
    } else {
        activeWmText_ = wmPrevText_;
        syncWatermarkToDoc();
    }
    wmEditing_ = false;
    wmImeComp_.clear();
    wmEditBuf_.clear();
    wmEditCaret_ = wmEditAnchor_ = 0;
    if (hwnd_) {
        if (!textEditing_ && !distEditing_) KillTimer(hwnd_, kTimerCaret);
        if (!textEditing_) ImmAssociateContext(hwnd_, nullptr);
        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

bool OverlayWindow::deleteWmSelection() {
    size_t a = std::min(wmEditAnchor_, wmEditCaret_);
    size_t b = std::max(wmEditAnchor_, wmEditCaret_);
    if (b > a && b <= wmEditBuf_.size()) {
        wmEditBuf_.erase(a, b - a);
        wmEditAnchor_ = wmEditCaret_ = a;
        return true;
    }
    return false;
}

void OverlayWindow::insertWmEditText(const std::wstring& s) {
    if (s.empty()) return;
    deleteWmSelection();
    size_t pos = std::min(wmEditCaret_, wmEditBuf_.size());
    std::wstring clean;
    for (wchar_t c : s) {
        if (c != L'\r' && c != L'\n' && wmEditBuf_.size() + clean.size() < 48) clean.push_back(c);
    }
    if (!clean.empty()) {
        wmEditBuf_.insert(pos, clean);
        wmEditCaret_ = wmEditAnchor_ = pos + clean.size();
        activeWmText_ = wmEditBuf_;
        syncWatermarkToDoc();
    }
}

bool OverlayWindow::handleWmEditKey(WPARAM wp, bool ctrl, bool shift) {
    if (!wmEditing_) return false;
    auto resetBlink = [&]() {
        caretVisible_ = true;
        if (hwnd_) {
            SetTimer(hwnd_, kTimerCaret, 530, nullptr);
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    };
    if (wp == VK_RETURN) { commitWmTextEdit(true); return true; }
    if (wp == VK_ESCAPE) { commitWmTextEdit(false); return true; }
    if (ctrl && wp == 'A') { wmEditAnchor_ = 0; wmEditCaret_ = wmEditBuf_.size(); resetBlink(); return true; }
    if (ctrl && (wp == 'C' || wp == 'X')) {
        size_t a = std::min(wmEditAnchor_, wmEditCaret_);
        size_t b = std::max(wmEditAnchor_, wmEditCaret_);
        if (b > a && b <= wmEditBuf_.size()) {
            copyTextToClipboard(hwnd_, wmEditBuf_.substr(a, b - a));
            if (wp == 'X') {
                deleteWmSelection();
                activeWmText_ = wmEditBuf_;
                syncWatermarkToDoc();
                resetBlink();
            }
        }
        return true;
    }
    if (ctrl && wp == 'V') {
        if (OpenClipboard(hwnd_)) {
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
                if (const auto* s = static_cast<const wchar_t*>(GlobalLock(h))) {
                    insertWmEditText(s);
                    GlobalUnlock(h);
                }
            }
            CloseClipboard();
        }
        resetBlink();
        return true;
    }
    if (wp == VK_BACK) {
        if (!deleteWmSelection() && wmEditCaret_ > 0 && !wmEditBuf_.empty()) {
            size_t delEnd = std::min(wmEditCaret_, wmEditBuf_.size());
            size_t delStart = delEnd - 1;
            if (delStart > 0 && wmEditBuf_[delStart] >= 0xDC00 && wmEditBuf_[delStart] <= 0xDFFF &&
                wmEditBuf_[delStart - 1] >= 0xD800 && wmEditBuf_[delStart - 1] <= 0xDBFF) {
                --delStart;
            }
            wmEditBuf_.erase(delStart, delEnd - delStart);
            wmEditCaret_ = wmEditAnchor_ = delStart;
        }
        activeWmText_ = wmEditBuf_;
        syncWatermarkToDoc();
        resetBlink();
        return true;
    }
    if (wp == VK_DELETE) {
        if (!deleteWmSelection() && wmEditCaret_ < wmEditBuf_.size()) {
            wmEditBuf_.erase(wmEditCaret_, 1);
        }
        activeWmText_ = wmEditBuf_;
        syncWatermarkToDoc();
        resetBlink();
        return true;
    }
    if (wp == VK_LEFT) {
        if (!shift && wmEditAnchor_ != wmEditCaret_) {
            wmEditCaret_ = wmEditAnchor_ = std::min(wmEditAnchor_, wmEditCaret_);
        } else if (wmEditCaret_ > 0) {
            --wmEditCaret_;
            if (!shift) wmEditAnchor_ = wmEditCaret_;
        }
        resetBlink();
        return true;
    }
    if (wp == VK_RIGHT) {
        if (!shift && wmEditAnchor_ != wmEditCaret_) {
            wmEditCaret_ = wmEditAnchor_ = std::max(wmEditAnchor_, wmEditCaret_);
        } else if (wmEditCaret_ < wmEditBuf_.size()) {
            ++wmEditCaret_;
            if (!shift) wmEditAnchor_ = wmEditCaret_;
        }
        resetBlink();
        return true;
    }
    if (wp == VK_HOME) { wmEditCaret_ = 0; if (!shift) wmEditAnchor_ = 0; resetBlink(); return true; }
    if (wp == VK_END)  { wmEditCaret_ = wmEditBuf_.size(); if (!shift) wmEditAnchor_ = wmEditCaret_; resetBlink(); return true; }
    return true;
}

bool OverlayWindow::handleWmEditChar(wchar_t ch) {
    if (!wmEditing_) return false;
    if (ch == L'\r' || ch == L'\n') { commitWmTextEdit(true); return true; }
    if (ch == L'\b' || ch < 0x20) return true;
    insertWmEditText(std::wstring(1, ch));
    caretVisible_ = true;
    if (hwnd_) {
        SetTimer(hwnd_, kTimerCaret, 530, nullptr);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return true;
}

void OverlayWindow::handleButtonClick(ActionId id) {
    // 正在打字时点字体/颜色/粗体/斜体/描边/描边色不中断编辑，直接实时生效！
    const bool isStyleBtn =
        static_cast<int>(id) >= static_cast<int>(ActionId::TextFont);
    if (!isStyleBtn) {
        commitTextEdit(true);
        if (angleWaitingSecondArm_) {
            angleWaitingSecondArm_ = false;
            hasDraft_ = false;
        }
    }
    if (id != ActionId::DistCustom && distEditing_) {
        commitDistEdit(true);
    }
    if (id != ActionId::WatermarkText && wmEditing_) {
        commitWmTextEdit(true);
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
        if (angleWaitingSecondArm_ && hasDraft_ && draftItem_.type == ToolType::Angle) {
            draftItem_.colorRgb = rgb;
        }
        if (!textEditing_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size())) {
            auto t = doc_.items()[selectedItem_].type;
            if (t != ToolType::Mosaic && t != ToolType::Blur && t != ToolType::SmartErase) {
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
            activeTool_ == ToolType::Triangle || activeTool_ == ToolType::Line ||
            activeTool_ == ToolType::Arrow || activeTool_ == ToolType::Distance ||
            activeTool_ == ToolType::Angle) {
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
        if (activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur || activeTool_ == ToolType::SmartErase) {
            activeTool_ = ToolType::None;
        } else {
            activeTool_ = lastMaskTool_;
        }
        selectedItem_ = -1;
        break;
    case ActionId::ToolRect:        selectSubTool(ToolType::Rect, lastShapeTool_); break;
    case ActionId::ToolEllipse:     selectSubTool(ToolType::Ellipse, lastShapeTool_); break;
    case ActionId::ToolTriangle:    selectSubTool(ToolType::Triangle, lastShapeTool_); break;
    case ActionId::ToolLine:        selectSubTool(ToolType::Line, lastShapeTool_); break;
    case ActionId::ToolArrow:       selectSubTool(ToolType::Arrow, lastShapeTool_); break;
    case ActionId::ToolDistance:    selectSubTool(ToolType::Distance, lastShapeTool_); break;
    case ActionId::ToolAngle:       selectSubTool(ToolType::Angle, lastShapeTool_); break;
    case ActionId::ToolPen:         selectSubTool(ToolType::Pen, lastBrushTool_); break;
    case ActionId::ToolHighlighter: selectSubTool(ToolType::Highlighter, lastBrushTool_); break;
    case ActionId::ToolMosaic:      selectSubTool(ToolType::Mosaic, lastMaskTool_); break;
    case ActionId::ToolBlur:        selectSubTool(ToolType::Blur, lastMaskTool_); break;
    case ActionId::ToolSmartErase:
        selectSubTool(ToolType::SmartErase, lastMaskTool_);
        maskBrushMode_ = false; // 智能橡皮擦默认矩形框选（随时可在右侧切换画笔涂抹）
        break;
    case ActionId::MaskBrush:
        maskBrushMode_ = true;
        if (activeTool_ != ToolType::Mosaic && activeTool_ != ToolType::Blur && activeTool_ != ToolType::SmartErase) activeTool_ = lastMaskTool_;
        selectedItem_ = -1;
        break;
    case ActionId::MaskRect:
        maskBrushMode_ = false;
        if (activeTool_ != ToolType::Mosaic && activeTool_ != ToolType::Blur && activeTool_ != ToolType::SmartErase) activeTool_ = lastMaskTool_;
        selectedItem_ = -1;
        break;
    case ActionId::ToolMagnifier:   toggleTool(ToolType::Magnifier); break;
    case ActionId::MagCircle:
        magnifierRectMode_ = false;
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Magnifier) {
            doc_.pushUndoSnapshot();
            doc_.itemsMut()[selectedItem_].magnifierRect = false;
        } else {
            activeTool_ = ToolType::Magnifier;
            selectedItem_ = -1;
        }
        break;
    case ActionId::MagRect:
        magnifierRectMode_ = true;
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Magnifier) {
            doc_.pushUndoSnapshot();
            doc_.itemsMut()[selectedItem_].magnifierRect = true;
        } else {
            activeTool_ = ToolType::Magnifier;
            selectedItem_ = -1;
        }
        break;
    case ActionId::ToolStep:        toggleTool(ToolType::Step); break;
    case ActionId::ToolText:        toggleTool(ToolType::Text); break;
    case ActionId::ToolWatermark: {
        if (activeTool_ == ToolType::Watermark) {
            activeTool_ = ToolType::None;
        } else {
            activeTool_ = ToolType::Watermark;
            selectedItem_ = -1;
            int wi = findWatermarkItem();
            if (wi >= 0) {
                const auto& a = doc_.items()[wi];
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
        break;
    }
    case ActionId::WatermarkText:
        beginWmTextEdit();
        break;
    case ActionId::WatermarkClear: {
        int wi = findWatermarkItem();
        if (wi >= 0) {
            doc_.removeAt(wi);
        }
        activeTool_ = ToolType::None;
        break;
    }
    case ActionId::Undo:            doc_.undo(); selectedItem_ = -1; wheelUndoItem_ = -2; break;
    case ActionId::Redo:            doc_.redo(); selectedItem_ = -1; wheelUndoItem_ = -2; break;
    case ActionId::Ocr:             triggerOcr(); return;
    case ActionId::Translate:       triggerTranslate(); return;
    case ActionId::QrScan:          triggerQrScan(); return;
    case ActionId::AddRegion:       beginAddRegion(); return;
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
        std::wstring curFam = (activeTool_ == ToolType::Watermark) ? activeWmFontFamily_
                            : (textEditing_ ? textFontFamily_
                                            : (selIsText ? doc_.items()[selectedItem_].fontFamily : activeFontFamily_));
        std::wstring picked;
        bool ok = pickFontFamilyMenu(hwnd_, menuPt, curFam, picked, hasBtnScr ? &btnScr : nullptr);
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        if (ok && !picked.empty()) {
            if (activeTool_ == ToolType::Watermark) {
                activeWmFontFamily_ = picked;
                int wi = ensureWatermarkItem(false);
                if (wi >= 0) {
                    doc_.pushUndoSnapshot();
                    doc_.itemsMut()[wi].fontFamily = picked;
                }
            } else {
                activeFontFamily_ = picked;
                if (textEditing_) {
                    textFontFamily_ = picked;
                    updateTextCaret();
                }
                applyToSelectedText([&](Annotation& a) { a.fontFamily = picked; });
            }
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
            if (activeTool_ == ToolType::Watermark) {
                activeWmColor_ = kPalette[idx];
                int wi = ensureWatermarkItem(false);
                if (wi >= 0) {
                    doc_.pushUndoSnapshot();
                    doc_.itemsMut()[wi].colorRgb = activeWmColor_;
                }
            } else {
                colorFor(activeTool_) = kPalette[idx];
                if (textEditing_) textColor_ = colorFor(activeTool_);
                applyColorToSelected(colorFor(activeTool_));
            }
        }
        break;
    }
    case ActionId::CustomColor: {
        uint32_t initC = (activeTool_ == ToolType::Watermark) ? activeWmColor_
                       : (textEditing_ ? textColor_ : colorFor(activeTool_));
        uint32_t picked = initC;
        if (pickCustomColor(initC, picked)) {
            if (activeTool_ == ToolType::Watermark) {
                activeWmColor_ = picked;
                int wi = ensureWatermarkItem(false);
                if (wi >= 0) {
                    doc_.pushUndoSnapshot();
                    doc_.itemsMut()[wi].colorRgb = picked;
                }
            } else {
                colorFor(activeTool_) = picked;
                if (textEditing_) textColor_ = picked;
                applyColorToSelected(picked);
            }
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
    case ActionId::DistUnitMm:
    case ActionId::DistUnitCm:
    case ActionId::DistUnitM:
    case ActionId::DistUnitKm: {
        DistanceUnit u = (id == ActionId::DistUnitMm) ? DistanceUnit::Mm
                       : (id == ActionId::DistUnitCm) ? DistanceUnit::Cm
                       : (id == ActionId::DistUnitM)  ? DistanceUnit::M : DistanceUnit::Km;
        activeDistUnit_ = u;
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Distance) {
            doc_.pushUndoSnapshot();
            doc_.itemsMut()[selectedItem_].distUnit = u;
        }
        break;
    }
    case ActionId::DistUnitMore: {
        const bool selIsDist = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                                doc_.items()[selectedItem_].type == ToolType::Distance);
        DistanceUnit curU = selIsDist ? doc_.items()[selectedItem_].distUnit : activeDistUnit_;
        POINT anchor{};
        RECT excl{};
        const RECT* pExcl = nullptr;
        for (const auto& b : outlineButtons_) {
            if (b.id == ActionId::DistUnitMore) {
                anchor = POINT{ virtualBounds_.left + static_cast<int>(std::lround(b.rect.left)),
                                virtualBounds_.top  + static_cast<int>(std::lround(b.rect.bottom)) + 2 };
                excl = RECT{ virtualBounds_.left + static_cast<int>(std::lround(b.rect.left)),
                             virtualBounds_.top  + static_cast<int>(std::lround(b.rect.top)),
                             virtualBounds_.left + static_cast<int>(std::lround(b.rect.right)),
                             virtualBounds_.top  + static_cast<int>(std::lround(b.rect.bottom)) };
                pExcl = &excl;
                break;
            }
        }
        DistanceUnit picked = curU;
        if (pickDistanceMoreUnitMenu(hwnd_, anchor, curU, picked, pExcl)) {
            activeDistUnit_ = picked;
            if (selIsDist) {
                doc_.pushUndoSnapshot();
                doc_.itemsMut()[selectedItem_].distUnit = picked;
            }
        }
        break;
    }
    case ActionId::DistDecimals: {
        const bool selIsDist = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                                doc_.items()[selectedItem_].type == ToolType::Distance);
        int curD = selIsDist ? doc_.items()[selectedItem_].distDecimals : activeDistDecimals_;
        POINT anchor{};
        RECT excl{};
        const RECT* pExcl = nullptr;
        for (const auto& b : outlineButtons_) {
            if (b.id == ActionId::DistDecimals) {
                anchor = POINT{ virtualBounds_.left + static_cast<int>(std::lround(b.rect.left)),
                                virtualBounds_.top  + static_cast<int>(std::lround(b.rect.bottom)) + 2 };
                excl = RECT{ virtualBounds_.left + static_cast<int>(std::lround(b.rect.left)),
                             virtualBounds_.top  + static_cast<int>(std::lround(b.rect.top)),
                             virtualBounds_.left + static_cast<int>(std::lround(b.rect.right)),
                             virtualBounds_.top  + static_cast<int>(std::lround(b.rect.bottom)) };
                pExcl = &excl;
                break;
            }
        }
        int picked = curD;
        if (pickDistanceDecimalsMenu(hwnd_, anchor, curD, picked, pExcl)) {
            activeDistDecimals_ = picked;
            if (selIsDist) {
                doc_.pushUndoSnapshot();
                doc_.itemsMut()[selectedItem_].distDecimals = picked;
            }
        }
        break;
    }
    case ActionId::DistCustom: {
        const bool selIsDist = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                                doc_.items()[selectedItem_].type == ToolType::Distance);
        beginDistEdit(selIsDist ? selectedItem_ : -1, true);
        break;
    }
    case ActionId::Angle360:
    case ActionId::Angle180: {
        AngleRange r = (id == ActionId::Angle360) ? AngleRange::Deg360 : AngleRange::Deg180;
        activeAngleRange_ = r;
        if (angleWaitingSecondArm_ && hasDraft_ && draftItem_.type == ToolType::Angle) {
            draftItem_.angleRange = r;
        }
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Angle) {
            doc_.pushUndoSnapshot();
            doc_.itemsMut()[selectedItem_].angleRange = r;
        }
        break;
    }
    case ActionId::AngleDeg:
    case ActionId::AngleRad: {
        AngleUnit u = (id == ActionId::AngleDeg) ? AngleUnit::Degree : AngleUnit::Radian;
        activeAngleUnit_ = u;
        if (angleWaitingSecondArm_ && hasDraft_ && draftItem_.type == ToolType::Angle) {
            draftItem_.angleUnit = u;
        }
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Angle) {
            doc_.pushUndoSnapshot();
            doc_.itemsMut()[selectedItem_].angleUnit = u;
        }
        break;
    }
    case ActionId::AngleDecimals: {
        const bool selIsAngle = (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                                 doc_.items()[selectedItem_].type == ToolType::Angle);
        int curD = selIsAngle ? doc_.items()[selectedItem_].angleDecimals : activeAngleDecimals_;
        POINT anchor{};
        RECT excl{};
        const RECT* pExcl = nullptr;
        for (const auto& b : outlineButtons_) {
            if (b.id == ActionId::AngleDecimals) {
                anchor = POINT{ virtualBounds_.left + static_cast<int>(std::lround(b.rect.left)),
                                virtualBounds_.top  + static_cast<int>(std::lround(b.rect.bottom)) + 2 };
                excl = RECT{
                    virtualBounds_.left + static_cast<int>(std::lround(b.rect.left)),
                    virtualBounds_.top  + static_cast<int>(std::lround(b.rect.top)),
                    virtualBounds_.left + static_cast<int>(std::lround(b.rect.right)),
                    virtualBounds_.top  + static_cast<int>(std::lround(b.rect.bottom))
                };
                pExcl = &excl;
                break;
            }
        }
        int picked = curD;
        if (pickDistanceDecimalsMenu(hwnd_, anchor, curD, picked, pExcl)) {
            activeAngleDecimals_ = picked;
            if (angleWaitingSecondArm_ && hasDraft_ && draftItem_.type == ToolType::Angle) {
                draftItem_.angleDecimals = picked;
            }
            if (selIsAngle) {
                doc_.pushUndoSnapshot();
                doc_.itemsMut()[selectedItem_].angleDecimals = picked;
            }
        }
        break;
    }
    }
    if (activeTool_ != ToolType::None && ocrOverlay_.active()) {
        ocrOverlay_.clear();
        ocrOverlayDragging_ = false;
        origPreviewVisible_ = false;
        origPreviewDragging_ = false;
    }
    InvalidateRect(hwnd_, nullptr, FALSE);
}

void OverlayWindow::layoutOrigPreview(float dpi) {
    origPreviewImgRect_ = {};
    origPreviewCloseRect_ = {};
    if (!hasSelection_ || !ocrOverlay_.active() || !origPreviewVisible_ || !screenBmp_) {
        origPreviewCardRect_ = {};
        return;
    }

    const float selW = static_cast<float>(rectW(selRect_));
    const float selH = static_cast<float>(rectH(selRect_));
    if (selW < 8.0f || selH < 8.0f) return;

    POINT centerScreen{
        (selRect_.left + selRect_.right) / 2 + virtualBounds_.left,
        (selRect_.top + selRect_.bottom) / 2 + virtualBounds_.top
    };
    RECT mon = getMonitorRectForPoint(centerScreen, virtualBounds_);
    const float hdrH = 26.0f * dpi;
    const float pad = 5.0f * dpi;
    const float gap = 10.0f * dpi;
    const float margin = 8.0f * dpi;
    const float maxCardH = std::max(80.0f * dpi, static_cast<float>(rectH(mon)) - margin * 2.0f);
    const float maxImgH = std::max(40.0f * dpi, maxCardH - hdrH - pad * 2.0f);

    if (!origPreviewCustomPos_) {
        const float rightAvail = static_cast<float>(mon.right - selRect_.right) - gap - margin - pad * 2.0f;
        const float leftAvail  = static_cast<float>(selRect_.left - mon.left) - gap - margin - pad * 2.0f;
        const bool useRight = (rightAvail >= selW) || (rightAvail >= leftAvail);
        const float availW = useRight ? rightAvail : leftAvail;
        if (availW < 110.0f * dpi) {
            // 左右均无足够留白（例如全屏截图）时不强行遮挡原图划词区域
            return;
        }
        float scale = std::min({ 1.0f, availW / selW, maxImgH / selH });
        float imgW = std::max(40.0f * dpi, selW * scale);
        float imgH = std::max(24.0f * dpi, selH * scale);
        float cardW = imgW + pad * 2.0f;
        float cardH = imgH + hdrH + pad * 2.0f;

        float cx = useRight
            ? (static_cast<float>(selRect_.right) + gap)
            : (static_cast<float>(selRect_.left) - gap - cardW);
        // 默认让原图图片顶边与选区顶边水平齐平，方便逐行并排对照
        float cy = static_cast<float>(selRect_.top) - hdrH - pad;
        cy = std::clamp(cy, static_cast<float>(mon.top) + margin,
                        std::max(static_cast<float>(mon.top) + margin, static_cast<float>(mon.bottom) - margin - cardH));
        cx = std::clamp(cx, static_cast<float>(mon.left) + margin,
                        std::max(static_cast<float>(mon.left) + margin, static_cast<float>(mon.right) - margin - cardW));
        origPreviewCardRect_ = D2D1::RectF(cx, cy, cx + cardW, cy + cardH);
    } else {
        float cardW = origPreviewCardRect_.right - origPreviewCardRect_.left;
        float cardH = origPreviewCardRect_.bottom - origPreviewCardRect_.top;
        if (cardW < 60.0f || cardH < 50.0f) return;
        float cx = std::clamp(origPreviewCardRect_.left, static_cast<float>(mon.left) + margin,
                              std::max(static_cast<float>(mon.left) + margin, static_cast<float>(mon.right) - margin - cardW));
        float cy = std::clamp(origPreviewCardRect_.top, static_cast<float>(mon.top) + margin,
                              std::max(static_cast<float>(mon.top) + margin, static_cast<float>(mon.bottom) - margin - cardH));
        origPreviewCardRect_ = D2D1::RectF(cx, cy, cx + cardW, cy + cardH);
    }

    origPreviewImgRect_ = D2D1::RectF(
        origPreviewCardRect_.left + pad,
        origPreviewCardRect_.top + hdrH + pad,
        origPreviewCardRect_.right - pad,
        origPreviewCardRect_.bottom - pad);
    const float btnSz = 20.0f * dpi;
    origPreviewCloseRect_ = D2D1::RectF(
        origPreviewCardRect_.right - pad - btnSz,
        origPreviewCardRect_.top + (hdrH - btnSz) * 0.5f + 1.0f * dpi,
        origPreviewCardRect_.right - pad,
        origPreviewCardRect_.top + (hdrH + btnSz) * 0.5f + 1.0f * dpi);
}

void OverlayWindow::drawOrigPreview(float dpi) {
    layoutOrigPreview(dpi);
    if (origPreviewCardRect_.right <= origPreviewCardRect_.left || !screenBmp_) return;

    ComPtr<ID2D1SolidColorBrush> bgBr, bdBr, txtBr, clsBgBr, clsFgBr;
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x0F172A, 0.94f), &bgBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0x475569, 0.92f), &bdBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0xCBD5E1, 1.0f), &txtBr);
    rt_->CreateSolidColorBrush(origPreviewCloseHover_ ? D2D1::ColorF(0xEF4444, 0.88f) : D2D1::ColorF(0x1E293B, 0.85f), &clsBgBr);
    rt_->CreateSolidColorBrush(D2D1::ColorF(0xF8FAFC, 1.0f), &clsFgBr);

    rt_->FillRoundedRectangle(D2D1::RoundedRect(origPreviewCardRect_, 8.0f * dpi, 8.0f * dpi), bgBr.Get());
    rt_->DrawRoundedRectangle(D2D1::RoundedRect(origPreviewCardRect_, 8.0f * dpi, 8.0f * dpi), bdBr.Get(), 1.2f * dpi);

    // 标题文字与右上角关闭按钮
    ComPtr<IDWriteTextFormat> fmt;
    if (SUCCEEDED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                 11.5f * dpi, L"zh-CN", &fmt))) {
        fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        D2D1_RECT_F titleR = D2D1::RectF(origPreviewCardRect_.left + 9.0f * dpi,
                                         origPreviewCardRect_.top + 2.0f * dpi,
                                         origPreviewCloseRect_.left - 4.0f * dpi,
                                         origPreviewCardRect_.top + 26.0f * dpi);
        const wchar_t* title = tr(StrId::OcrOvOrigTitle);
        rt_->DrawTextW(title, static_cast<UINT32>(wcslen(title)), fmt.Get(), titleR, txtBr.Get());

        fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        rt_->FillRoundedRectangle(D2D1::RoundedRect(origPreviewCloseRect_, 4.0f * dpi, 4.0f * dpi), clsBgBr.Get());
        rt_->DrawTextW(L"✕", 1, fmt.Get(), origPreviewCloseRect_, clsFgBr.Get());
    }

    // 绘制干净原图（已合并模式下直接画合并图，绝不露桌面空白背景）
    if (mergedMode_ && ensureMergedBitmap()) {
        rt_->DrawBitmap(mergedBmp_.Get(), origPreviewImgRect_, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        D2D1_RECT_F srcR = D2D1::RectF(static_cast<float>(selRect_.left), static_cast<float>(selRect_.top),
                                       static_cast<float>(selRect_.right), static_cast<float>(selRect_.bottom));
        rt_->DrawBitmap(screenBmp_.Get(), origPreviewImgRect_, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, srcR);
    }
    rt_->DrawRectangle(origPreviewImgRect_, bdBr.Get(), 1.0f);
}

void OverlayWindow::handleOcrOverlayAction(OcrOverlayLayer::Action act) {
    if (act == OcrOverlayLayer::Action::CopiedText) {
        toastText_ = ocrOverlay_.isTranslateMode() ? tr(StrId::ToastTransCopied) : tr(StrId::ToastOcrCopied);
        toastUntil_ = GetTickCount64() + 1400;
        InvalidateRect(hwnd_, nullptr, FALSE);
    } else if (act == OcrOverlayLayer::Action::SwitchToPanel) {
        const bool wasTrans = ocrOverlay_.isTranslateMode();
        OcrResult cachedOcr = ocrOverlay_.lastOcrResult();
        ocrOverlay_.clear();
        ocrOverlayDragging_ = false;
        origPreviewVisible_ = false;
        origPreviewDragging_ = false;
        if (wasTrans) {
            showTranslateResultPanel(hInst_, hwnd_,
                                     lastTransDir_.empty() ? L"en-zh" : lastTransDir_,
                                     lastTransText_, lastTransBilingual_,
                                     lastTransLineCount_, lastTransMs_,
                                     selRectScreen(), false, [this]() {
                if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastTransCopied));
                close();
            }, lastTransTable_);
        } else {
            showOcrResultPanel(hInst_, hwnd_, cachedOcr, selRectScreen(), false, [this]() {
                if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastOcrCopied));
                close();
            });
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    } else if (act == OcrOverlayLayer::Action::Closed) {
        ocrOverlayDragging_ = false;
        origPreviewVisible_ = false;
        origPreviewDragging_ = false;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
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
    // 多选区点文字识别：先像钉图一样合并成一张完整图呈现，再直接对合并图做文字识别（覆盖层/侧边栏均 1:1 精准对齐）
    if (!fromFollow && selRegion_.isMulti()) {
        commitMultiRegionsToMerged();
    }
    const bool useOverlay = fromFollow
        ? (ocrOverlay_.active() && !isOcrResultPanelOpen())
        : getActiveAppSettings().ocrOverlayMode;

    if (!fromFollow) {
        if (useOverlay && ocrOverlay_.active() && !ocrOverlay_.isTranslateMode()) {
            ocrOverlay_.clear();
            ocrOverlayDragging_ = false;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (!useOverlay && isOcrResultPanelOpen() && !isOcrResultPanelTranslateMode()) {
            closeOcrResultPanel();
            return;
        }
    }
    commitTextEdit(true);
    commitDistEdit(true);
    commitWmTextEdit(true);
    if (!fromFollow) {
        activeTool_ = ToolType::None;
        selectedItem_ = -1;
    }
    ocrBusy_ = true;
    ocrOverlayReqMode_ = useOverlay;
    uint32_t seq = ++ocrSeq_;
    lastOcrSelRect_ = selRect_;

    ImageBuffer merged = composeActiveOutput();
    ImageBuffer cropped = flattenAlphaOnWhite(merged);
    if (useOverlay) {
        closeOcrResultPanel();
        lastOcrCrop_ = cropped;
    } else {
        ocrOverlay_.clear();
        ocrOverlayDragging_ = false;
        // 立即按当前选区尺寸/位置贴边展开或随动调整面板（参考 sniplite panel_place）
        placeOcrPanelForRect(hInst_, hwnd_, selRectScreen(), false, tr(StrId::StatusOcrRunning), [this]() {
            if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastOcrCopied));
            close();
        });
    }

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
    // 多选区点翻译：先像钉图一样合并成一张完整图呈现，再直接对合并图做识别与翻译
    if (!fromFollow && selRegion_.isMulti()) {
        commitMultiRegionsToMerged();
    }
    const bool useOverlay = fromFollow
        ? (ocrOverlay_.active() && !isOcrResultPanelOpen())
        : getActiveAppSettings().ocrOverlayMode;

    if (!fromFollow) {
        if (useOverlay && ocrOverlay_.active() && ocrOverlay_.isTranslateMode()) {
            ocrOverlay_.clear();
            ocrOverlayDragging_ = false;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        if (!useOverlay && isOcrResultPanelOpen() && isOcrResultPanelTranslateMode()) {
            closeOcrResultPanel();
            return;
        }
    }
    // 按当前翻译引擎做前置校验：离线模式才检查 translate 文件夹；在线模式仅校验接口地址/模型/API Key，不要求离线文件夹！
    const AppSettings curTransSettings = getActiveAppSettings();
    const bool isOnlineTrans = (curTransSettings.translateProvider != TranslateOffline);
    std::wstring transErr;
    if (!validateTranslateReady(curTransSettings, transErr)) {
        showTranslateResultPanel(hInst_, hwnd_, L"en-zh", transErr, L"", 0, 0.0, selRectScreen(), false, nullptr);
        if (cb_.onNotify) {
            cb_.onNotify(kAppName, isOnlineTrans ? transErr.c_str() : tr(StrId::ErrTransMissing));
        }
        return;
    }
    commitTextEdit(true);
    commitDistEdit(true);
    commitWmTextEdit(true);
    if (!fromFollow) {
        activeTool_ = ToolType::None;
        selectedItem_ = -1;
    }
    translateBusy_ = true;
    transOverlayReqMode_ = useOverlay;
    uint32_t seq = ++translateSeq_;
    lastOcrSelRect_ = selRect_;

    ImageBuffer merged = composeActiveOutput();
    ImageBuffer cropped = flattenAlphaOnWhite(merged);
    if (useOverlay) {
        closeOcrResultPanel();
        lastOcrCrop_ = cropped;
    } else {
        ocrOverlay_.clear();
        ocrOverlayDragging_ = false;
        placeOcrPanelForRect(hInst_, hwnd_, selRectScreen(), true,
                             isOnlineTrans ? tr(StrId::StatusTransOnlineRunning) : tr(StrId::StatusTransRunning), [this]() {
            if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastTransCopied));
            close();
        });
    }

    POINT ptScreen{ selRect_.left + virtualBounds_.left, selRect_.top + virtualBounds_.top };
    float dpi = getDpiScaleForPoint(ptScreen);
    HWND targetHwnd = hwnd_;
    const wchar_t* errOcrFail    = tr(StrId::ErrOcrFail);
    const wchar_t* errNoTransTxt = tr(StrId::ErrNoTransText);
    const wchar_t* errTransFail  = isOnlineTrans ? tr(StrId::ErrTransOnlineFail) : tr(StrId::ErrTransFail);

    InvalidateRect(hwnd_, nullptr, FALSE);
    std::thread([img = std::move(cropped), dpi, seq, targetHwnd, errOcrFail, errNoTransTxt, errTransFail]() mutable {
        auto* payload = new TranslatePanelPayload();
        OcrResult ocr = OcrClient::instance().recognize(img, dpi);
        if (!ocr.ok) {
            payload->error = ocr.error.empty() ? errOcrFail : ocr.error;
        } else if (ocr.plainText.empty()) {
            payload->error = errNoTransTxt;
        } else {
            // 按自然段聚类后的段落文本批量送翻，与原图覆盖层 1:1 映射且语义连贯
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

            // 若 OCR 识别为表格，将非空单元格追加进同一次批量送翻，零额外 IPC 开销同步生成译文表格 & Markdown
            std::vector<std::wstring> batchInputs = srcLines;
            std::vector<std::wstring> tableCells;
            const size_t paraCount = srcLines.size();
            if (ocr.isTable && !ocr.tableText.empty()) {
                tableCells = extractTsvNonEmptyCells(ocr.tableText);
                batchInputs.insert(batchInputs.end(), tableCells.begin(), tableCells.end());
            }

            TranslateBatchResult tr = TranslateClient::instance().translateLines(batchInputs);
            if (!tr.ok) {
                payload->error = tr.error.empty() ? errTransFail : tr.error;
            } else {
                payload->ok = true;
                payload->direction = tr.direction;
                payload->ocrText = ocr.plainText;
                payload->lineCount = std::min(paraCount, tr.lines.size());
                payload->totalMs = ocr.msFind + ocr.msRead + tr.elapsedMs;
                payload->ocr = std::move(ocr);
                payload->translatedParagraphs.assign(tr.lines.begin(),
                                                     tr.lines.begin() + static_cast<ptrdiff_t>(payload->lineCount));
                for (size_t i = 0; i < payload->lineCount; ++i) {
                    if (i > 0) {
                        payload->translatedText += L"\r\n";
                        payload->bilingualText += L"\r\n\r\n";
                    }
                    payload->translatedText += tr.lines[i];
                    payload->bilingualText += srcLines[i] + L"\r\n→ " + tr.lines[i];
                }
                if (!tableCells.empty() && tr.lines.size() >= paraCount + tableCells.size()) {
                    std::vector<std::wstring> trCells(
                        tr.lines.begin() + static_cast<ptrdiff_t>(paraCount),
                        tr.lines.begin() + static_cast<ptrdiff_t>(paraCount + tableCells.size()));
                    payload->translatedTableText = rebuildTsvWithTranslatedCells(payload->ocr.tableText, trCells);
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
    commitDistEdit(true);
    commitWmTextEdit(true);
    ImageBuffer cropped = composeActiveOutput();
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
    commitDistEdit(true);
    commitWmTextEdit(true);
    if (mergedMode_ || selRegion_.isMulti()) {
        toastText_ = tr(StrId::ToastScrollMultiUnsupported);
        toastUntil_ = GetTickCount64() + 2000;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }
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
    commitDistEdit(true);
    commitWmTextEdit(true);
    if (hasSelection_ && rectW(selRect_) > 0 && rectH(selRect_) > 0) {
        ImageBuffer out = composeActiveOutput();
        const bool copied = copyImageToClipboard(ownerMsgHwnd_, out);
        auto histFn = cb_.onRecordHistory;
        auto notifyFn = cb_.onNotify;
        std::wstring ocrTxt = lastOcrText_;
        std::wstring trTxt = lastTransText_;
        close();
        if (histFn) histFn(out, L"截图", ocrTxt, trTxt);
        if (!copied && notifyFn) notifyFn(kAppName, L"复制到剪贴板失败，可能被其他程序占用");
        return;
    }
    close();
}

void OverlayWindow::finishPinAndClose() {
    commitTextEdit(true);
    commitDistEdit(true);
    commitWmTextEdit(true);
    if (hasSelection_ && rectW(selRect_) > 0 && rectH(selRect_) > 0 && cb_.onPin) {
        ImageBuffer out = composeActiveOutput();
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
    commitDistEdit(true);
    commitWmTextEdit(true);
    if (!hasSelection_ || rectW(selRect_) <= 0 || rectH(selRect_) <= 0) {
        close();
        return;
    }
    ImageBuffer out = composeActiveOutput();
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
            (hasSelection_ && ((subSliderHit_.right > subSliderHit_.left && pointInRectF(pt, subSliderHit_)) ||
                               (outlineSliderHit_.right > outlineSliderHit_.left && pointInRectF(pt, outlineSliderHit_)) ||
                               (wmAngleHit_.right > wmAngleHit_.left && pointInRectF(pt, wmAngleHit_)) ||
                               (wmOpacityHit_.right > wmOpacityHit_.left && pointInRectF(pt, wmOpacityHit_))))) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        if (hasSelection_) {
            if (const auto* tbBtn = hitTestToolbar(pt)) {
                bool isEditBox = (tbBtn->id == ActionId::DistCustom && distEditing_ && distEditInBar_) ||
                                 (tbBtn->id == ActionId::WatermarkText && wmEditing_);
                SetCursor(LoadCursorW(nullptr, isEditBox ? IDC_IBEAM : IDC_HAND));
                return TRUE;
            }
            if (ocrOverlay_.active()) {
                if (origPreviewVisible_ && origPreviewCardRect_.right > origPreviewCardRect_.left &&
                    pointInRectF(pt, origPreviewCardRect_)) {
                    SetCursor(LoadCursorW(nullptr, pointInRectF(pt, origPreviewCloseRect_) ? IDC_HAND : IDC_SIZEALL));
                    return TRUE;
                }
                D2D1_RECT_F selF = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                               (float)selRect_.right, (float)selRect_.bottom);
                if (ocrOverlay_.isCursorHand(pt, selF)) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
                if (ocrOverlay_.isCursorIBeam(pt, selF)) {
                    SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                    return TRUE;
                }
            }
        }
        if (distEditing_ && !distEditInBar_ && distEditIdx_ >= 0 &&
            distEditIdx_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[distEditIdx_].type == ToolType::Distance) {
            const auto& item = doc_.items()[distEditIdx_];
            std::wstring lbl = distEditBuf_ + L" " + distanceUnitLabel(item.distUnit);
            D2D1_RECT_F rc = AnnotationDocument::distanceLabelRect(item.start, item.end, item.strokeWidth, lbl, 1.0f);
            if (pointInRectF(pt, rc)) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
        }
        if (addingRegion_) {
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return TRUE;
        }
        if (hasSelection_ && (activeTool_ == ToolType::None || activeTool_ == ToolType::Watermark)) {
            int h = hitTestResizeHandle(pt, dpi);
            if (h == 0 || h == 4) { SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE)); return TRUE; }
            if (h == 2 || h == 6) { SetCursor(LoadCursorW(nullptr, IDC_SIZENESW)); return TRUE; }
            if (h == 1 || h == 5) { SetCursor(LoadCursorW(nullptr, IDC_SIZENS));   return TRUE; }
            if (h == 3 || h == 7) { SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));   return TRUE; }
            if (hoverItem_ < 0 && pointInSelection(pt)) {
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
            // 旋转编辑态：把鼠标世界点逆旋转回文字局部坐标系再命中框 / 缩放手柄
            POINT q = pt;
            if (textEditAngle_ != 0.0f) {
                D2D1_POINT_2F localPt = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)));
                q = POINT{ static_cast<LONG>(std::lround(localPt.x)), static_cast<LONG>(std::lround(localPt.y)) };
            }
            if (std::hypot(q.x - outer.right, q.y - outer.bottom) <= 10.0f * dpi) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                return TRUE;
            }
            if (pointInRectF(q, tb)) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            if (pointInRectF(q, outer)) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                return TRUE;
            }
        }
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Angle) {
            const auto& a = doc_.items()[selectedItem_];
            const D2D1_POINT_2F arcH = angleArcHandlePos(a.start, a.end, a.angleEnd,
                                                          a.angleRange, 1.0f, a.angleArcR);
            for (D2D1_POINT_2F hp : { a.start, a.end, a.angleEnd, arcH }) {
                if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
            }
        }
        // 测量：起终点两个端点手柄，命中给手型（无中间点、无整体缩放）
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Distance) {
            const auto& a = doc_.items()[selectedItem_];
            for (D2D1_POINT_2F hp : { a.start, a.end }) {
                if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
            }
        }
        // 三角形：所有顶点 + 每段中点拖出柄（含闭合边），命中给手型
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Triangle) {
            const auto& a = doc_.items()[selectedItem_];
            const auto v = triangleVertices(a.start, a.end, a.points);
            for (const auto& hp : v)
                if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
                }
            for (const auto& hp : polygonMidHandles(v))
                if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
                }
        }
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Arrow) {
            const auto& a = doc_.items()[selectedItem_];
            const D2D1_POINT_2F m = arrowMidPoint(a.start, a.end, a.arrowMid, a.arrowKind);
            for (D2D1_POINT_2F hp : { a.start, a.end, m }) {
                if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
            }
        }
        // 直线：所有锚点 + 每段中点拖出柄，命中给手型（与按下判定同一套几何）
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Line) {
            const auto& a = doc_.items()[selectedItem_];
            const auto anchors = lineAnchorPoints(a.start, a.end, a.points);
            const auto handles = lineMidHandles(anchors, a.arrowKind == ArrowKind::Curved);
            for (const auto& hp : anchors)
                if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
                }
            for (const auto& hp : handles)
                if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
                }
        }
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            isRotatableToolOrdinal(static_cast<int>(doc_.items()[selectedItem_].type))) {
            const auto& a = doc_.items()[selectedItem_];
            const D2D1_RECT_F lr = rotatableLocalRect(a, 4.0f);
            // 顶部旋转手柄：鼠标移上去给手型，与按下命中用同一套通用几何
            D2D1_POINT_2F hp = rotateHandlePos(lr, a.textAngle, 18.0f);
            if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            // 右下缩放手柄：旋转后角点（与按下命中一致，不再用 AABB 右下角）
            D2D1_POINT_2F corner = rotatedCorner(lr, a.textAngle);
            if (std::hypot(pt.x - corner.x, pt.y - corner.y) <= 10.0f * dpi) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                return TRUE;
            }
            // 方形：四角内部圆角柄，鼠标移上去给手型
            if (a.type == ToolType::Rect) {
                for (const auto& hp2 : cornerHandlePositions(makeNormRectF(a.start, a.end), 24.0f, a.cornerRadii, a.textAngle)) {
                    if (std::hypot(pt.x - hp2.x, pt.y - hp2.y) <= 10.0f * dpi) {
                        SetCursor(LoadCursorW(nullptr, IDC_HAND));
                        return TRUE;
                    }
                }
            }
        }
        // 右下角整体缩放圆点：序号/放大镜/遮挡/画笔/角度 选中后命中给斜向缩放光标
        // 矩形/椭圆（可旋转）已在上方用 rotatedCorner 处理，这里排除，避免用 AABB 角点误命中
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            hasCornerResize(doc_.items()[selectedItem_].type) &&
            !isRotatableToolOrdinal(static_cast<int>(doc_.items()[selectedItem_].type))) {
            const auto& a = doc_.items()[selectedItem_];
            D2D1_POINT_2F hdl = cornerResizeHandlePos(doc_.boundsOf(a), D2D1::Point2F(), 4.0f);
            if (std::hypot(pt.x - hdl.x, pt.y - hdl.y) <= 10.0f * dpi) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZENWSE));
                return TRUE;
            }
        }
        if (hasSelection_ && !textEditing_ && hoverItem_ >= 0) {
            SetCursor(LoadCursorW(nullptr, hoverItem_ == selectedItem_ ? IDC_SIZEALL : IDC_HAND));
            return TRUE;
        }
        if (hasSelection_ && activeTool_ == ToolType::Text && pointInSelection(pt)) {
            SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            return TRUE;
        }
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return TRUE;
    }

    case WM_TIMER:
        if (wp == kTimerCaret && (textEditing_ || distEditing_ || wmEditing_)) {
            caretVisible_ = !caretVisible_;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (wp == kTimerHoverAnim) {
            stepHoverAnim();
            return 0;
        }
        if (wp == kTimerRepaint) {
            KillTimer(hwnd_, kTimerRepaint);
            repaintPending_ = false;
            lastRepaintTick_ = GetTickCount64();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        break;

    case WM_SMART_HIT: {
        // 后台查询完成：用当前鼠标点重取一次（命中缓存，主线程零阻塞）
        if (!smartSelectEnabled_ || hasSelection_ || dragMode_ != DragMode::None) return 0;
        updateHoverWindow(lastMousePt_);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (!hasSelection_ && dragMode_ == DragMode::None && hoverChain_.size() > 1) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            if (delta != 0) {
                cycleHoverLevel(delta > 0 ? 1 : -1);
                return 0;
            }
        }
        if (textEditing_) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            textFontSize_ = wheelScaleStep(textFontSize_, delta, 2.0f, 12.0f, 120.0f);
            updateTextCaret();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        auto pushWheelUndoOnce = [&](int itemIdx) {
            const ULONGLONG nowMs = GetTickCount64();
            if (itemIdx != wheelUndoItem_ || nowMs - wheelUndoAtMs_ > 400) {
                doc_.pushUndoSnapshot();
            }
            wheelUndoItem_ = itemIdx;
            wheelUndoAtMs_ = nowMs;
        };
        if (hasSelection_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Text) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            pushWheelUndoOnce(selectedItem_);
            auto& a = doc_.itemsMut()[selectedItem_];
            a.fontSize = wheelScaleStep(a.fontSize, delta, 2.0f, 12.0f, 120.0f);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (hasSelection_) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            // 水印工具：滚轮调字号（与二级栏字号滑块同一份默认值；选中其它图元时不抢滚轮）
            if (activeTool_ == ToolType::Watermark && selectedItem_ < 0) {
                activeWmFontSize_ = wheelScaleStep(activeWmFontSize_, delta, 2.0f, kMinFontSize, kMaxFontSize);
                pushWheelUndoOnce(-100);
                if (ensureWatermarkItem(false) >= 0) syncWatermarkToDoc();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size())) {
                auto& a = doc_.itemsMut()[selectedItem_];
                // 滚轮 = 操作工具条滑动条；选中图元只改它自己，不写回当前工具默认值。
                // 遮挡强度与大小已拆成两个字段：马赛克/模糊只改强度（块/半径），笔刷直径与几何不动；
                // 智能橡皮擦没有强度参数，滚轮不反应；其余工具仍改 strokeWidth（线宽/画笔粗细）
                if (a.type == ToolType::Mosaic || a.type == ToolType::Blur) {
                    pushWheelUndoOnce(selectedItem_);
                    a.maskStrength = wheelScaleStep(a.maskStrength, delta, 1.0f, kMinStrokeW, kMaxMaskStrength);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                if (a.type == ToolType::SmartErase) return 0;
                if (a.type == ToolType::Arrow || a.type == ToolType::Line ||
                    a.type == ToolType::Step || a.type == ToolType::Pen ||
                    a.type == ToolType::Highlighter || a.type == ToolType::Angle ||
                    a.type == ToolType::Distance || a.type == ToolType::Triangle ||
                    a.type == ToolType::Rect || a.type == ToolType::Ellipse) {
                    pushWheelUndoOnce(selectedItem_);
                    a.strokeWidth = wheelScaleStep(a.strokeWidth, delta, 1.0f, kMinStrokeW, kMaxStrokeW);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                if (a.type == ToolType::Magnifier) {
                    // 3.C：放大镜滚轮维持只改内部放大倍率，尺寸交给右下角圆点
                    pushWheelUndoOnce(selectedItem_);
                    const float z = std::clamp(
                        std::round((a.zoom + (delta > 0 ? 0.2f : -0.2f)) * 10.0f) * 0.1f,
                        kMinZoom, kMaxZoom);
                    a.zoom = z;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
            }
            // 未选中具体图元：按当前工具调默认值（绘制新标注前的粗细与倍率）
            if (activeTool_ == ToolType::Arrow || activeTool_ == ToolType::Line ||
                activeTool_ == ToolType::Step || activeTool_ == ToolType::Mosaic ||
                activeTool_ == ToolType::Blur ||
                activeTool_ == ToolType::SmartErase || activeTool_ == ToolType::Pen ||
                activeTool_ == ToolType::Highlighter || activeTool_ == ToolType::Angle ||
                activeTool_ == ToolType::Distance || activeTool_ == ToolType::Triangle ||
                activeTool_ == ToolType::Rect || activeTool_ == ToolType::Ellipse) {
                const bool maskTool = (activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur ||
                                       activeTool_ == ToolType::SmartErase);
                strokeWFor(activeTool_) = wheelScaleStep(strokeWFor(activeTool_), delta, 1.0f, kMinStrokeW,
                                                    maskTool ? kMaxMaskStrength : kMaxStrokeW);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (activeTool_ == ToolType::Magnifier) {
                activeZoom_ = std::clamp(
                    std::round((activeZoom_ + (delta > 0 ? 0.2f : -0.2f)) * 10.0f) * 0.1f,
                    kMinZoom, kMaxZoom);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        break;
    }

    case WM_IME_STARTCOMPOSITION:
        if (wmEditing_) {
            for (const auto& b : subButtons_) {
                if (b.id == ActionId::WatermarkText) {
                    if (HIMC himc = ImmGetContext(hwnd)) {
                        COMPOSITIONFORM cf{};
                        cf.dwStyle = CFS_POINT;
                        cf.ptCurrentPos = POINT{ static_cast<LONG>(b.rect.left + 6.0f), static_cast<LONG>(b.rect.bottom + 2.0f) };
                        ImmSetCompositionWindow(himc, &cf);
                        ImmReleaseContext(hwnd, himc);
                    }
                    break;
                }
            }
        } else if (textEditing_) {
            updateTextCaret();
        }
        return DefWindowProcW(hwnd, msg, wp, lp);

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
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            if (lp & GCS_RESULTSTR) {
                wmImeComp_.clear();
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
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
        if (wmEditing_) {
            wmImeComp_.clear();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        if (textEditing_) {
            imeCompStr_.clear();
            updateTextCaret();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);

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

        if (ocrOverlayReqMode_) {
            if (!result.ok) {
                toastText_ = result.error.empty() ? tr(StrId::ErrOcrFail) : result.error;
                toastUntil_ = GetTickCount64() + 1800;
            } else if (result.lines.empty()) {
                ocrOverlay_.clear();
                toastText_ = tr(StrId::OcrStatusEmpty);
                toastUntil_ = GetTickCount64() + 1600;
            } else {
                if (!result.plainText.empty()) lastOcrText_ = result.plainText;
                ocrOverlay_.loadResult(lastOcrCrop_, result, nullptr, false);
                origPreviewVisible_ = ocrOverlay_.active();
                origPreviewCustomPos_ = false;
            }
        } else if (isOcrResultPanelOpen() && !isOcrResultPanelTranslateMode()) {
            // 若用户在识别途中主动关闭了面板，则不再重新弹出（参考 sniplite job_done）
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
        if (transOverlayReqMode_) {
            if (!p->ok) {
                toastText_ = p->error.empty() ? tr(StrId::ErrTransFail) : p->error;
                toastUntil_ = GetTickCount64() + 1800;
            } else if (p->ocr.lines.empty()) {
                ocrOverlay_.clear();
                toastText_ = tr(StrId::ErrNoTransText);
                toastUntil_ = GetTickCount64() + 1600;
            } else {
                if (!p->ocrText.empty()) lastOcrText_ = p->ocrText;
                lastTransText_ = p->translatedText;
                lastTransDir_ = p->direction;
                lastTransBilingual_ = p->bilingualText;
                lastTransTable_ = p->translatedTableText;
                lastTransLineCount_ = p->lineCount;
                lastTransMs_ = p->totalMs;
                ocrOverlay_.loadResult(lastOcrCrop_, p->ocr, &p->translatedParagraphs, true);
                const float sx = (lastOcrCrop_.width > 0)
                    ? (static_cast<float>(rectW(selRect_)) / static_cast<float>(lastOcrCrop_.width)) : 1.0f;
                const float sy = (lastOcrCrop_.height > 0)
                    ? (static_cast<float>(rectH(selRect_)) / static_cast<float>(lastOcrCrop_.height)) : 1.0f;
                if (!ocrOverlay_.isTranslationOverlayClean(sx, sy)) {
                    // 版面复杂或译文严重溢挤/重叠时不强行糊在原图上，直接自动在侧边栏清晰展示
                    ocrOverlay_.clear();
                    ocrOverlayDragging_ = false;
                    origPreviewVisible_ = false;
                    origPreviewDragging_ = false;
                    toastText_ = tr(StrId::ToastTransFallbackPanel);
                    toastUntil_ = GetTickCount64() + 2200;
                    showTranslateResultPanel(hInst_, hwnd_, p->direction, p->translatedText, p->bilingualText,
                                             p->lineCount, p->totalMs, selRectScreen(), false, [this]() {
                        if (cb_.onNotify) cb_.onNotify(kAppName, tr(StrId::ToastTransCopied));
                        close();
                    }, p->translatedTableText);
                } else {
                    origPreviewVisible_ = ocrOverlay_.active();
                    origPreviewCustomPos_ = false;
                }
            }
        } else if (isOcrResultPanelOpen() && isOcrResultPanelTranslateMode()) {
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
                }, p->translatedTableText);
            }
        }
        delete p;
        InvalidateRect(hwnd_, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        lastMousePt_ = pt;
        lastClickAddedItem_ = false;
        lastClickStartedEmptyText_ = false;

        // 先检查工具栏与粗细/字号/描边拖动条（打字时操作样式不打断输入）
        if (hasSelection_ && !addingRegion_) {
            if (subSliderHit_.right > subSliderHit_.left && pointInRectF(pt, subSliderHit_)) {
                if (distEditing_) commitDistEdit(true);
                if (wmEditing_) commitWmTextEdit(true);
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
            if (wmAngleHit_.right > wmAngleHit_.left && pointInRectF(pt, wmAngleHit_)) {
                if (wmEditing_) commitWmTextEdit(true);
                draggingSlider_ = ActiveSlider::WmAngle;
                sliderUndoPushed_ = false;
                applyWmAngleFromX(static_cast<float>(pt.x));
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wmOpacityHit_.right > wmOpacityHit_.left && pointInRectF(pt, wmOpacityHit_)) {
                if (wmEditing_) commitWmTextEdit(true);
                draggingSlider_ = ActiveSlider::WmOpacity;
                sliderUndoPushed_ = false;
                applyWmOpacityFromX(static_cast<float>(pt.x));
                SetCapture(hwnd_);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (const auto* btn = hitTestToolbar(pt)) {
                if (btn->id == ActionId::WatermarkText && wmEditing_) {
                    wmEditAnchor_ = wmEditCaret_ = wmEditBuf_.size();
                    caretVisible_ = true;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                if (btn->id == ActionId::DistCustom && distEditing_ && distEditInBar_) {
                    distEditAnchor_ = distEditCaret_ = distEditBuf_.size();
                    caretVisible_ = true;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                handleButtonClick(btn->id);
                return 0;
            }
            // 点击工具栏/属性栏/描边栏内部空白或数值文字处不穿透到画布，也不打断打字
            if (pointInRectF(pt, mainBarRect_) ||
                (subBarRect_.right > subBarRect_.left && pointInRectF(pt, subBarRect_)) ||
                (outlineBarRect_.right > outlineBarRect_.left && pointInRectF(pt, outlineBarRect_))) {
                if (distEditing_) commitDistEdit(true);
                if (wmEditing_) commitWmTextEdit(true);
                return 0;
            }
        }

        if (wmEditing_) {
            commitWmTextEdit(true);
            return 0;
        }

        if (distEditing_) {
            if (!distEditInBar_ && distEditIdx_ >= 0 && distEditIdx_ < static_cast<int>(doc_.items().size()) &&
                doc_.items()[distEditIdx_].type == ToolType::Distance) {
                const auto& item = doc_.items()[distEditIdx_];
                std::wstring lbl = distEditBuf_ + L" " + distanceUnitLabel(item.distUnit);
                D2D1_RECT_F rc = AnnotationDocument::distanceLabelRect(item.start, item.end, item.strokeWidth, lbl, 1.0f);
                if (pointInRectF(pt, rc)) {
                    size_t pos = AnnotationDocument::hitTestDistanceInlineCaret(
                        item.start, item.end, item.strokeWidth, item.distUnit, distEditBuf_,
                        D2D1::Point2F((float)pt.x, (float)pt.y), 1.0f);
                    distEditCaret_ = pos;
                    if (!(GetKeyState(VK_SHIFT) & 0x8000)) {
                        distEditAnchor_ = pos;
                    }
                    distEditSelecting_ = true;
                    SetCapture(hwnd_);
                    caretVisible_ = true;
                    SetTimer(hwnd_, kTimerCaret, 530, nullptr);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
            }
            commitDistEdit(true);
            return 0;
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
            // 框 / 手柄判定用局部点；hitTestActiveTextPos 内部已自带逆旋转，仍传世界点
            POINT q = pt;
            if (textEditAngle_ != 0.0f) {
                D2D1_POINT_2F localPt = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)));
                q = POINT{ static_cast<LONG>(std::lround(localPt.x)), static_cast<LONG>(std::lround(localPt.y)) };
            }
            if (std::hypot(q.x - outer.right, q.y - outer.bottom) <= 10.0f * dpi) {
                textResizingBox_ = true;
                resizeStartFontSize_ = textFontSize_;
                resizeStartBaseH_ = std::max(16.0f, outer.bottom - textPos_.y);
                SetCapture(hwnd_);
                return 0;
            }
            if (pointInRectF(q, tb)) {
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
            if (pointInRectF(q, outer)) {
                textMovingBox_ = true;
                SetCapture(hwnd_);
                return 0;
            }

            bool wasBlank = true;
            for (wchar_t ch : textBuf_) {
                if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') { wasBlank = false; break; }
            }
            commitTextEdit(true);
            if (activeTool_ == ToolType::Text && pointInSelection(pt) && wasBlank) {
                beginTextEdit(pt, -1);
            }
            return 0;
        }

        float dpi = getDpiScaleForPoint(POINT{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top });
        if (hasSelection_ && !addingRegion_ && ocrOverlay_.active()) {
            if (origPreviewVisible_ && origPreviewCardRect_.right > origPreviewCardRect_.left &&
                pointInRectF(pt, origPreviewCardRect_)) {
                if (pointInRectF(pt, origPreviewCloseRect_)) {
                    origPreviewVisible_ = false;
                    origPreviewCloseHover_ = false;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                origPreviewDragging_ = true;
                origPreviewCustomPos_ = true;
                origPreviewDragOffset_ = POINT{
                    pt.x - static_cast<int>(std::lround(origPreviewCardRect_.left)),
                    pt.y - static_cast<int>(std::lround(origPreviewCardRect_.top))
                };
                SetCapture(hwnd_);
                return 0;
            }
            D2D1_RECT_F selF = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                           (float)selRect_.right, (float)selRect_.bottom);
            OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
            if (ocrOverlay_.onLButtonDown(pt, selF, dpi, act)) {
                ocrOverlayDragging_ = true;
                SetCapture(hwnd_);
                handleOcrOverlayAction(act);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        dragStartPt_ = pt;

        if (addingRegion_) {
            dragMode_ = DragMode::AddRegion;
            hasAddPreview_ = false;
            addPreviewRect_ = RECT{ pt.x, pt.y, pt.x, pt.y };
            SetCapture(hwnd_);
            return 0;
        }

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

        // 角度工具两步绘制第 2 步：单击确定第二条边完成绘制
        if (angleWaitingSecondArm_ && hasDraft_ && draftItem_.type == ToolType::Angle && pointInSelection(pt)) {
            float ex = static_cast<float>(pt.x);
            float ey = static_cast<float>(pt.y);
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                float ddx = ex - draftItem_.start.x;
                float ddy = ey - draftItem_.start.y;
                float len = std::hypot(ddx, ddy);
                if (len > 1.0f) {
                    constexpr float kPi12 = 0.2617993878f; // 15° 吸附步长
                    float baseA = std::atan2(draftItem_.end.y - draftItem_.start.y, draftItem_.end.x - draftItem_.start.x);
                    float rel = std::atan2(ddy, ddx) - baseA;
                    float snapped = baseA + std::round(rel / kPi12) * kPi12;
                    ex = draftItem_.start.x + std::cos(snapped) * len;
                    ey = draftItem_.start.y + std::sin(snapped) * len;
                }
            }
            draftItem_.angleEnd = D2D1::Point2F(ex, ey);
            if (std::hypot(draftItem_.angleEnd.x - draftItem_.start.x, draftItem_.angleEnd.y - draftItem_.start.y) >= 4.0f) {
                doc_.pushUndoSnapshot();
                doc_.add(std::move(draftItem_));
            }
            angleWaitingSecondArm_ = false;
            hasDraft_ = false;
            selectedItem_ = -1;
            hoverItem_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        // 检测是否点中已选中角度标注的 3 个端点手柄 + 弧中点半径手柄（端点优先）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Angle) {
            const auto& a = doc_.items()[selectedItem_];
            D2D1_POINT_2F pts[4] = { a.start, a.end, a.angleEnd,
                angleArcHandlePos(a.start, a.end, a.angleEnd, a.angleRange, 1.0f, a.angleArcR) };
            for (int k = 0; k < 4; ++k) {
                if (std::hypot(pt.x - pts[k].x, pt.y - pts[k].y) <= 10.0f * dpi) {
                    angleDragHandle_ = k;
                    movedAnnotation_ = false;
                    dragMode_ = DragMode::DragAngleHandle;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
        }

        // 测量：命中起/终端点手柄 → 拖动改距离（无中间点、无整体缩放）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Distance) {
            const auto& a = doc_.items()[selectedItem_];
            D2D1_POINT_2F pts[2] = { a.start, a.end };
            for (int k = 0; k < 2; ++k) {
                if (std::hypot(pt.x - pts[k].x, pt.y - pts[k].y) <= 10.0f * dpi) {
                    distDragHandle_ = k;
                    movedAnnotation_ = false;
                    dragMode_ = DragMode::DragDistHandle;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
        }

        // 三角形：命中已有顶点 → 拖动改位置；命中段中点柄 → 拖一次新增一个顶点（顶点优先）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Triangle) {
            const auto& a = doc_.items()[selectedItem_];
            const auto v = triangleVertices(a.start, a.end, a.points);
            for (size_t k = 0; k < v.size(); ++k) {
                if (std::hypot(pt.x - v[k].x, pt.y - v[k].y) <= 10.0f * dpi) {
                    triAnchorIdx_ = static_cast<int>(k);
                    triSegIdx_ = -1;
                    movedAnnotation_ = false;
                    dragMode_ = DragMode::DragTriAnchor;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
            const auto handles = polygonMidHandles(v);
            for (size_t k = 0; k < handles.size(); ++k) {
                if (std::hypot(pt.x - handles[k].x, pt.y - handles[k].y) <= 10.0f * dpi) {
                    triSegIdx_ = static_cast<int>(k);
                    triAnchorIdx_ = -1;
                    triSegPendingAdd_ = true;
                    movedAnnotation_ = false;
                    dragMode_ = DragMode::DragTriMidHandle;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
        }

        // 直线：命中已有锚点 → 拖动改位置；命中段中点柄 → 拖一次新增一个锚点（锚点优先）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Line) {
            const auto& a = doc_.items()[selectedItem_];
            const auto anchors = lineAnchorPoints(a.start, a.end, a.points);
            for (size_t k = 0; k < anchors.size(); ++k) {
                if (std::hypot(pt.x - anchors[k].x, pt.y - anchors[k].y) <= 10.0f * dpi) {
                    lineAnchorIdx_ = static_cast<int>(k);
                    movedAnnotation_ = false;
                    dragMode_ = DragMode::DragLineAnchor;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
            const auto handles = lineMidHandles(anchors, a.arrowKind == ArrowKind::Curved);
            for (size_t k = 0; k < handles.size(); ++k) {
                if (std::hypot(pt.x - handles[k].x, pt.y - handles[k].y) <= 10.0f * dpi) {
                    lineSegIdx_ = static_cast<int>(k);
                    lineSegPendingAdd_ = true;
                    movedAnnotation_ = false;
                    dragMode_ = DragMode::DragLineMidHandle;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
        }

        // 检测是否点中已选中箭头标注的头 / 中 / 尾三个控制点
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Arrow) {
            const auto& a = doc_.items()[selectedItem_];
            const D2D1_POINT_2F m = arrowMidPoint(a.start, a.end, a.arrowMid, a.arrowKind);
            DragMode hitMode = DragMode::None;
            if (std::hypot(pt.x - a.end.x, pt.y - a.end.y) <= 10.0f * dpi) hitMode = DragMode::DragArrowHead;
            else if (std::hypot(pt.x - a.start.x, pt.y - a.start.y) <= 10.0f * dpi) hitMode = DragMode::DragArrowTail;
            else if (std::hypot(pt.x - m.x, pt.y - m.y) <= 10.0f * dpi) hitMode = DragMode::DragArrowMid;
            if (hitMode != DragMode::None) {
                movedAnnotation_ = false;
                dragMode_ = hitMode;
                SetCapture(hwnd_);
                return 0;
            }
        }

        // 可旋转标注（文字 / 矩形 / 椭圆）的选中手柄：四角圆角柄 > 顶部旋转手柄 > 右下缩放手柄
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            isRotatableToolOrdinal(static_cast<int>(doc_.items()[selectedItem_].type))) {
            const auto& a = doc_.items()[selectedItem_];
            const D2D1_RECT_F lr = rotatableLocalRect(a, 4.0f);
            const D2D1_POINT_2F c = rectCenterF(lr);
            const D2D1_RECT_F baseRc = (a.type == ToolType::Text) ? lr : makeNormRectF(a.start, a.end);
            // 方形：四角内部控制点（优先，避免与右下缩放圆点抢命中）
            if (a.type == ToolType::Rect) {
                const auto handles = cornerHandlePositions(baseRc, 24.0f, a.cornerRadii, a.textAngle);
                for (int k = 0; k < 4; ++k) {
                    if (std::hypot(pt.x - handles[k].x, pt.y - handles[k].y) <= 10.0f * dpi) {
                        cornerDragIdx_ = k;
                        cornerDragShift_ = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                        cornerDragStartR_ = a.cornerRadii;
                        cornerDragStartProj_ = cornerRadiusProjection(
                            baseRc, k,
                            toLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)),
                                         rectCenterF(baseRc), a.textAngle));
                        movedAnnotation_ = false;
                        dragMode_ = DragMode::DragCornerRadius;
                        SetCapture(hwnd_);
                        return 0;
                    }
                }
            }
            // 顶部旋转手柄（拖拽绕局部矩形中心旋转）
            D2D1_POINT_2F hp = rotateHandlePos(lr, a.textAngle, 18.0f);
            if (std::hypot(pt.x - hp.x, pt.y - hp.y) <= 10.0f * dpi) {
                rotateLastPointer_ = static_cast<float>(std::atan2(pt.y - c.y, pt.x - c.x) * 180.0 / 3.14159265358979323846);
                movedAnnotation_ = false;
                dragMode_ = DragMode::RotateTextAnnotation;
                SetCapture(hwnd_);
                return 0;
            }
            // 矩形 / 椭圆：旋转后的右下角 → 几何整体缩放（文字走下面的字号缩放专用分支）
            if (a.type != ToolType::Text) {
                D2D1_POINT_2F corner = rotatedCorner(lr, a.textAngle);
                if (std::hypot(pt.x - corner.x, pt.y - corner.y) <= 10.0f * dpi) {
                    resizeItemSnapshot_ = a;
                    resizeItemCenter_ = rectCenterF(baseRc);
                    resizeItemBaseDist_ = std::max(1.0f, std::hypot(corner.x - resizeItemCenter_.x,
                                                                     corner.y - resizeItemCenter_.y));
                    movedAnnotation_ = false;
                    dragMode_ = DragMode::ResizeItem;
                    SetCapture(hwnd_);
                    return 0;
                }
            }
        }

        // 检测是否点中已选中文字标注的右下角缩放手柄（拉大拉小字号）
        if (selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[selectedItem_].type == ToolType::Text) {
            const auto& a = doc_.items()[selectedItem_];
            auto sz = AnnotationDocument::textBoundsFor(a.text, a.fontSize, a.bold, a.italic, a.fontFamily);
            D2D1_RECT_F lr = D2D1::RectF(a.start.x - 4.0f, a.start.y - 4.0f,
                                         a.start.x + sz.width + 4.0f, a.start.y + sz.height + 4.0f);
            D2D1_POINT_2F c{ (lr.left + lr.right) * 0.5f, (lr.top + lr.bottom) * 0.5f };
            D2D1_POINT_2F corner = rotateAroundPoint(D2D1::Point2F(lr.right, lr.bottom), c, a.textAngle);
            if (std::hypot(pt.x - corner.x, pt.y - corner.y) <= 10.0f * dpi) {
                resizeStartFontSize_ = a.fontSize;
                resizeStartBaseH_ = std::max(16.0f, lr.bottom - a.start.y);
                movedAnnotation_ = false;
                dragMode_ = DragMode::ResizeTextAnnotation;
                SetCapture(hwnd_);
                return 0;
            }
        }

        // 右下角整体缩放圆点：按下存快照 + 固定中心 + 初始距，拖拽时按累计 factor 从快照重算
        // 矩形/椭圆（可旋转）已在上方用 rotatedCorner 命中，这里排除以免重复命中
        if (hasSelection_ && !textEditing_ && selectedItem_ >= 0 &&
            selectedItem_ < static_cast<int>(doc_.items().size()) &&
            hasCornerResize(doc_.items()[selectedItem_].type) &&
            !isRotatableToolOrdinal(static_cast<int>(doc_.items()[selectedItem_].type))) {
            const auto& a = doc_.items()[selectedItem_];
            D2D1_RECT_F bb = doc_.boundsOf(a);
            D2D1_POINT_2F c = rectCenterF(bb);
            D2D1_POINT_2F hdl = cornerResizeHandlePos(bb, D2D1::Point2F(), 4.0f);
            if (std::hypot(pt.x - hdl.x, pt.y - hdl.y) <= 10.0f * dpi) {
                resizeItemSnapshot_ = a;
                resizeItemCenter_ = c;
                resizeItemBaseDist_ = std::max(1.0f, std::hypot(hdl.x - c.x, hdl.y - c.y));
                movedAnnotation_ = false;
                dragMode_ = DragMode::ResizeItem;
                SetCapture(hwnd_);
                return 0;
            }
        }

        // 优先检测是否点中已有标注图元（涂抹打码模式下直接继续补涂不抢选旧马赛克，右键退回指针即可随时选中/拖动/删除）
        const bool paintingMaskNow = (activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur || activeTool_ == ToolType::SmartErase) && maskBrushMode_;
        if (!paintingMaskNow && pointInSelection(pt)) {
            int hit = doc_.hitTest(D2D1::Point2F((float)pt.x, (float)pt.y));
            if (hit >= 0) {
                selectedRegionIdx_ = -1;
                if (hit == selectedItem_) {
                    // 已选中图元：直接拖动移动
                    movedAnnotation_ = false;
                    dragMode_ = DragMode::MoveAnnotation;
                    SetCapture(hwnd_);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                // 未选中图元：先进入待判定态（单击选中才出现蓝框；若直接拖拽且当前为绘制工具，则转为新建标注不误拖旧元素）
                pendingSelectIdx_ = hit;
                dragStartPt_ = pt;
                dragMode_ = DragMode::PendingSelect;
                SetCapture(hwnd_);
                return 0;
            }
        }

        // 未命中已有图元时，执行当前标注工具的新建绘制（水印为一键满铺模式，无需拖拽新建）
        if (activeTool_ != ToolType::None && activeTool_ != ToolType::Watermark && pointInSelection(pt)) {
            if (activeTool_ == ToolType::Text) {
                selectedItem_ = -1;
                hoverItem_ = -1;
                beginTextEdit(pt, -1);
                lastClickStartedEmptyText_ = true;
                return 0;
            }
            if (activeTool_ == ToolType::Step) {
                doc_.pushUndoSnapshot();
                Annotation a;
                a.type = ToolType::Step;
                a.colorRgb = colorFor(activeTool_);
                a.strokeWidth = strokeWFor(activeTool_);
                a.stepNumber = doc_.nextStepNumber();
                a.start = D2D1::Point2F((float)pt.x, (float)pt.y);
                a.end = a.start;
                doc_.add(std::move(a));
                lastClickAddedItem_ = true;
                selectedItem_ = -1;
                hoverItem_ = -1;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            dragMode_ = DragMode::DrawAnnotation;
            shiftLineActive_ = false;
            shiftAnchorIdx_ = 0;
            draftItem_ = Annotation{};
            draftItem_.type = activeTool_;
            draftItem_.colorRgb = colorFor(activeTool_);
            draftItem_.strokeWidth = strokeWFor(activeTool_);
            draftItem_.maskStrength = std::min(strokeWFor(activeTool_), kMaxMaskStrength);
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
            if (activeTool_ == ToolType::Pen || activeTool_ == ToolType::Highlighter ||
                ((activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur || activeTool_ == ToolType::SmartErase) && maskBrushMode_)) {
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

        if (pointInSelection(pt)) {
            selectedItem_ = -1;
            if (selRegion_.isMulti()) {
                selectedRegionIdx_ = selRegion_.hitTestSubRect(pt);
                dragStartRegions_ = selRegion_.rects();
                movingAllRegions_ = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            } else {
                selectedRegionIdx_ = -1;
                movingAllRegions_ = true;
            }
            dragMode_ = DragMode::MoveSelection;
            dragStartSel_ = selRect_;
            SetCapture(hwnd_);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (selRegion_.isMulti() && (selectedRegionIdx_ >= 0 || selectedItem_ >= 0)) {
            selectedRegionIdx_ = -1;
            selectedItem_ = -1;
            InvalidateRect(hwnd_, nullptr, FALSE);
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
        if (draggingSlider_ == ActiveSlider::WmAngle) {
            applyWmAngleFromX(static_cast<float>(pt.x));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (draggingSlider_ == ActiveSlider::WmOpacity) {
            applyWmOpacityFromX(static_cast<float>(pt.x));
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (origPreviewDragging_ && hasSelection_ && ocrOverlay_.active() && origPreviewVisible_) {
            float cardW = origPreviewCardRect_.right - origPreviewCardRect_.left;
            float cardH = origPreviewCardRect_.bottom - origPreviewCardRect_.top;
            float nx = static_cast<float>(pt.x - origPreviewDragOffset_.x);
            float ny = static_cast<float>(pt.y - origPreviewDragOffset_.y);
            origPreviewCardRect_ = D2D1::RectF(nx, ny, nx + cardW, ny + cardH);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (ocrOverlayDragging_ && hasSelection_ && ocrOverlay_.active()) {
            float dpi = getDpiScaleForPoint(POINT{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top });
            D2D1_RECT_F selF = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                           (float)selRect_.right, (float)selRect_.bottom);
            ocrOverlay_.onMouseMove(pt, selF, dpi);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (textResizingBox_ && textEditing_) {
            // 缩放按文字局部坐标的垂直距离算，旋转态下先逆旋转鼠标点
            D2D1_POINT_2F localPt = activeTextLocalPoint(D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y)));
            float curH = std::max(12.0f, localPt.y - textPos_.y);
            textFontSize_ = std::clamp(resizeStartFontSize_ * (curH / resizeStartBaseH_), 12.0f, 120.0f);
            updateTextCaret();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (distEditSelecting_ && distEditing_ && !distEditInBar_ && distEditIdx_ >= 0 &&
            distEditIdx_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[distEditIdx_].type == ToolType::Distance) {
            const auto& item = doc_.items()[distEditIdx_];
            distEditCaret_ = AnnotationDocument::hitTestDistanceInlineCaret(
                item.start, item.end, item.strokeWidth, item.distUnit, distEditBuf_,
                D2D1::Point2F((float)pt.x, (float)pt.y), 1.0f);
            caretVisible_ = true;
            SetTimer(hwnd_, kTimerCaret, 530, nullptr);
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (angleWaitingSecondArm_ && hasDraft_ && draftItem_.type == ToolType::Angle) {
            float ex = static_cast<float>(pt.x);
            float ey = static_cast<float>(pt.y);
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                float ddx = ex - draftItem_.start.x;
                float ddy = ey - draftItem_.start.y;
                float len = std::hypot(ddx, ddy);
                if (len > 1.0f) {
                    constexpr float kPi12 = 0.2617993878f; // 15° 吸附步长
                    float baseA = std::atan2(draftItem_.end.y - draftItem_.start.y, draftItem_.end.x - draftItem_.start.x);
                    float rel = std::atan2(ddy, ddx) - baseA;
                    float snapped = baseA + std::round(rel / kPi12) * kPi12;
                    ex = draftItem_.start.x + std::cos(snapped) * len;
                    ey = draftItem_.start.y + std::sin(snapped) * len;
                }
            }
            draftItem_.angleEnd = D2D1::Point2F(ex, ey);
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
                selRegion_.setSingle(selRect_);
            }
        } else if (dragMode_ == DragMode::AddRegion) {
            if (std::abs(pt.x - dragStartPt_.x) > 3 || std::abs(pt.y - dragStartPt_.y) > 3) {
                hasAddPreview_ = true;
                addPreviewRect_ = normalizeRect(dragStartPt_.x, dragStartPt_.y, pt.x, pt.y);
                addPreviewRect_.left   = std::clamp<int>(addPreviewRect_.left, 0, screenImg_.width);
                addPreviewRect_.top    = std::clamp<int>(addPreviewRect_.top, 0, screenImg_.height);
                addPreviewRect_.right  = std::clamp<int>(addPreviewRect_.right, addPreviewRect_.left, screenImg_.width);
                addPreviewRect_.bottom = std::clamp<int>(addPreviewRect_.bottom, addPreviewRect_.top, screenImg_.height);
            }
        } else if (dragMode_ == DragMode::MoveSelection) {
            if (selRegion_.isMulti()) {
                selRegion_.rectsMut() = dragStartRegions_;
                RECT imgBounds{ 0, 0, screenImg_.width, screenImg_.height };
                int offX = pt.x - dragStartPt_.x;
                int offY = pt.y - dragStartPt_.y;
                if (movingAllRegions_ || selectedRegionIdx_ < 0) {
                    selRegion_.translateAll(offX, offY, imgBounds);
                } else {
                    selRegion_.translateAt(selectedRegionIdx_, offX, offY, imgBounds);
                }
                syncSelectionBounds();
            } else {
                int w = rectW(dragStartSel_), h = rectH(dragStartSel_);
                int nx = std::clamp<int>(dragStartSel_.left + (pt.x - dragStartPt_.x), 0, screenImg_.width - w);
                int ny = std::clamp<int>(dragStartSel_.top + (pt.y - dragStartPt_.y), 0, screenImg_.height - h);
                int deltaX = nx - selRect_.left;
                int deltaY = ny - selRect_.top;
                selRect_ = RECT{ nx, ny, nx + w, ny + h };
                selRegion_.setSingle(selRect_);
                if (mergedMode_ && (deltaX != 0 || deltaY != 0)) {
                    // 拖动合并图时，同步平移后来画在合并图上的所有标注
                    for (int i = 0; i < static_cast<int>(doc_.items().size()); ++i) {
                        doc_.moveAt(i, static_cast<float>(deltaX), static_cast<float>(deltaY));
                    }
                }
            }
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
            selRegion_.setSingle(selRect_);
            if (isOcrResultPanelOpen()) ocrPanelSyncPending_ = true;
        } else if (dragMode_ == DragMode::DrawAnnotation && hasDraft_) {
            float ex = static_cast<float>(pt.x);
            float ey = static_cast<float>(pt.y);
            // 按住 Shift 锁定正方形/正圆，或锁定直线/距离为 0°/45°/90° 方向（箭头改用 Shift 判尾部尖）
            if (GetKeyState(VK_SHIFT) & 0x8000) {
                float ddx = ex - draftItem_.start.x;
                float ddy = ey - draftItem_.start.y;
                if (draftItem_.type == ToolType::Rect || draftItem_.type == ToolType::Ellipse ||
                    draftItem_.type == ToolType::Triangle ||
                    (draftItem_.type == ToolType::Magnifier && draftItem_.magnifierRect)) {
                    float side = std::max(std::abs(ddx), std::abs(ddy));
                    ex = draftItem_.start.x + (ddx >= 0 ? side : -side);
                    ey = draftItem_.start.y + (ddy >= 0 ? side : -side);
                } else if (draftItem_.type == ToolType::Line ||
                           draftItem_.type == ToolType::Distance || draftItem_.type == ToolType::Angle) {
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
            if (draftItem_.type == ToolType::Arrow) {
                draftItem_.arrowTapered = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            }
            if (draftItem_.type == ToolType::Pen || draftItem_.type == ToolType::Highlighter ||
                ((draftItem_.type == ToolType::Mosaic || draftItem_.type == ToolType::Blur || draftItem_.type == ToolType::SmartErase) && !draftItem_.points.empty())) {
                const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                if (shiftDown && !draftItem_.points.empty()) {
                    if (!shiftLineActive_) {
                        shiftLineActive_ = true;
                        shiftAnchorIdx_ = draftItem_.points.size() - 1;
                    }
                    // 按住 Shift：从锚点到当前鼠标位置拉出 360° 任意角度笔直直线
                    draftItem_.end = D2D1::Point2F(ex, ey);
                    draftItem_.points.resize(shiftAnchorIdx_ + 1);
                    draftItem_.points.push_back(draftItem_.end);
                } else {
                    shiftLineActive_ = false;
                    if (draftItem_.points.empty() ||
                        std::hypot(ex - draftItem_.points.back().x, ey - draftItem_.points.back().y) >= 2.0f) {
                        draftItem_.points.push_back(draftItem_.end);
                    }
                }
            }
        } else if (dragMode_ == DragMode::DragAngleHandle && selectedItem_ >= 0 &&
                   selectedItem_ < static_cast<int>(doc_.items().size()) &&
                   doc_.items()[selectedItem_].type == ToolType::Angle) {
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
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
        } else if (dragMode_ == DragMode::DragDistHandle && distDragHandle_ >= 0 &&
                   selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                   doc_.items()[selectedItem_].type == ToolType::Distance) {
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
            const D2D1_POINT_2F cur = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y));
            if (distDragHandle_ == 0) a.start = cur;
            else a.end = cur;
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if ((dragMode_ == DragMode::DragTriAnchor || dragMode_ == DragMode::DragTriMidHandle) &&
                   selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                   doc_.items()[selectedItem_].type == ToolType::Triangle) {
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
            const D2D1_POINT_2F cur = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y));
            // 首次操作先把派生 3 顶点固化进 points，之后形状完全由顶点序列决定
            if (a.points.empty()) a.points = triangleVertices(a.start, a.end, a.points);
            if (dragMode_ == DragMode::DragTriMidHandle) {
                if (triSegPendingAdd_) {
                    a.points.insert(a.points.begin() + triSegIdx_ + 1, cur);
                    triSegPendingAdd_ = false;
                    triAnchorIdx_ = triSegIdx_ + 1; // 后续持续更新这个新顶点
                } else if (triAnchorIdx_ >= 0 && triAnchorIdx_ < static_cast<int>(a.points.size())) {
                    a.points[triAnchorIdx_] = cur;
                }
            } else if (triAnchorIdx_ >= 0 && triAnchorIdx_ < static_cast<int>(a.points.size())) {
                a.points[triAnchorIdx_] = cur;
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if ((dragMode_ == DragMode::DragLineAnchor || dragMode_ == DragMode::DragLineMidHandle) &&
                   selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                   doc_.items()[selectedItem_].type == ToolType::Line) {
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
            const D2D1_POINT_2F cur = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y));
            const bool fine = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (dragMode_ == DragMode::DragLineMidHandle) {
                // 首次移动把新锚点插到该段中间，之后持续更新它 → 一段变两段，锚点 +1
                if (lineSegPendingAdd_) {
                    a.points.insert(a.points.begin() + lineSegIdx_, cur);
                    lineSegPendingAdd_ = false;
                } else {
                    a.points[lineSegIdx_] = cur;
                }
            } else {
                // 锚点索引：0=起点、末位=终点，中间是 a.points[k-1]
                if (lineAnchorIdx_ == 0) a.start = cur;
                else if (lineAnchorIdx_ == static_cast<int>(a.points.size()) + 1) a.end = cur;
                else a.points[lineAnchorIdx_ - 1] = cur;
            }
            a.arrowKind = fine ? ArrowKind::Curved : ArrowKind::Elbow;
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if ((dragMode_ == DragMode::DragArrowHead || dragMode_ == DragMode::DragArrowTail ||
                    dragMode_ == DragMode::DragArrowMid) &&
                   selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                   doc_.items()[selectedItem_].type == ToolType::Arrow) {
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
            const D2D1_POINT_2F cur = D2D1::Point2F(static_cast<float>(pt.x), static_cast<float>(pt.y));
            const bool fine = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (dragMode_ == DragMode::DragArrowMid) {
                // 拖中间点：不按 Shift 成折线、按 Shift 成曲线（曲线始终经过中间点）
                a.arrowMid = cur;
                a.arrowKind = fine ? ArrowKind::Curved : ArrowKind::Elbow;
            } else {
                // 头/尾端点：另一端与中间点都不动，只把当前端点跟到鼠标；2.B 取消 Shift 15° 吸附，全程自由角度不卡顿
                if (dragMode_ == DragMode::DragArrowHead) a.end = cur;
                else a.start = cur;
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if (dragMode_ == DragMode::RotateTextAnnotation && selectedItem_ >= 0 &&
                   selectedItem_ < static_cast<int>(doc_.items().size())) {
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
            const D2D1_RECT_F lr = rotatableLocalRect(a, 4.0f);
            D2D1_POINT_2F c = rectCenterF(lr);
            float pointer = static_cast<float>(std::atan2(pt.y - c.y, pt.x - c.x) * 180.0 / 3.14159265358979323846);
            float delta = pointer - rotateLastPointer_;
            if (delta > 180.0f) delta -= 360.0f;
            if (delta < -180.0f) delta += 360.0f;
            // Shift 不再是 15° 吸附：改为 ×0.1 精细微调，指针极角保持连续，避免临界抖动
            a.textAngle += rotationStep(delta, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            rotateLastPointer_ = pointer;
        } else if (dragMode_ == DragMode::ResizeTextAnnotation && selectedItem_ >= 0 &&
                   selectedItem_ < static_cast<int>(doc_.items().size())) {
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
            float curH = std::max(12.0f, static_cast<float>(pt.y) - a.start.y);
            a.fontSize = std::clamp(resizeStartFontSize_ * (curH / resizeStartBaseH_), 12.0f, 120.0f);
        } else if (dragMode_ == DragMode::DragCornerRadius && cornerDragIdx_ >= 0 &&
                   selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size()) &&
                   doc_.items()[selectedItem_].type == ToolType::Rect) {
            // 方形四角圆角柄：鼠标逆旋转回局部后按角平分线投影增量改半径（按下不动不跳变）
            auto& a = doc_.itemsMut()[selectedItem_];
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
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
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if (dragMode_ == DragMode::ResizeItem && selectedItem_ >= 0 &&
                   selectedItem_ < static_cast<int>(doc_.items().size())) {
            // 右下角圆点整体缩放：按「当前鼠标到固定中心距离 / 初始距离」算累计 factor，
            // 每帧从按下时快照重算，避免逐帧累积误差；中心固定不动，圆点不会跑。
            if (!movedAnnotation_) {
                doc_.pushUndoSnapshot();
                movedAnnotation_ = true;
            }
            const float d = std::hypot(static_cast<float>(pt.x) - resizeItemCenter_.x,
                                      static_cast<float>(pt.y) - resizeItemCenter_.y);
            const float rawFactor = d / resizeItemBaseDist_;
            const float factor = std::clamp(rawFactor, 0.15f, 6.0f); // 几何缩放仍 6 倍封顶
            auto& a = doc_.itemsMut()[selectedItem_];
            a = resizeItemSnapshot_;
            const bool isAngle = (a.type == ToolType::Angle);
            scaleItemGeometry(resizeItemCenter_, factor, a.start, a.end, a.points,
                              isAngle ? &a.angleEnd : nullptr,
                              isAngle ? &a.angleArcR : nullptr,
                              (a.type == ToolType::Rect) ? &a.cornerRadii : nullptr);
            // 序号圆圈半径由 strokeWidth 派生；宽度用未截断的比值，一次拖动即可到上限（几何仍 6 倍）
            if (a.type == ToolType::Step)
                a.strokeWidth = scaleClamped(resizeItemSnapshot_.strokeWidth, rawFactor,
                                             kMinStrokeW, kMaxStrokeW);
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if (dragMode_ == DragMode::PendingSelect) {
            float moved = std::hypot(static_cast<float>(pt.x - dragStartPt_.x),
                                     static_cast<float>(pt.y - dragStartPt_.y));
            if (moved >= 5.0f) {
                if (activeTool_ == ToolType::None || activeTool_ == ToolType::Watermark) {
                    // 无标注工具或水印满铺模式下，拖拽即选中并移动该图元
                    if (pendingSelectIdx_ >= 0 && pendingSelectIdx_ < static_cast<int>(doc_.items().size())) {
                        selectedItem_ = pendingSelectIdx_;
                        hoverItem_ = selectedItem_;
                        adoptSelectedTool(doc_.items()[selectedItem_].type, activeTool_,
                                          lastShapeTool_, lastBrushTool_, lastMaskTool_);
                        pendingSelectIdx_ = -1;
                        dragMode_ = DragMode::MoveAnnotation;
                        doc_.pushUndoSnapshot();
                        movedAnnotation_ = true;
                        doc_.moveAt(selectedItem_, static_cast<float>(pt.x - dragStartPt_.x),
                                    static_cast<float>(pt.y - dragStartPt_.y));
                        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                                     MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
                    } else {
                        pendingSelectIdx_ = -1;
                        dragMode_ = DragMode::None;
                    }
                } else if (activeTool_ != ToolType::Text && activeTool_ != ToolType::Step) {
                    // 当前处于绘制类标注工具：直接拖拽视为新建标注，从原始按下点起笔，不误拖旧图元
                    pendingSelectIdx_ = -1;
                    selectedItem_ = -1;
                    hoverItem_ = -1;
                    dragMode_ = DragMode::DrawAnnotation;
                    shiftLineActive_ = false;
                    shiftAnchorIdx_ = 0;
                    draftItem_ = Annotation{};
                    draftItem_.type = activeTool_;
                    draftItem_.colorRgb = colorFor(activeTool_);
                    draftItem_.strokeWidth = strokeWFor(activeTool_);
                    draftItem_.maskStrength = std::min(strokeWFor(activeTool_), kMaxMaskStrength);
                    draftItem_.zoom = activeZoom_;
            draftItem_.magnifierRect = magnifierRectMode_;
            draftItem_.distUnit = activeDistUnit_;
            draftItem_.distDecimals = activeDistDecimals_;
            draftItem_.distHasCustom = activeDistHasCustom_;
            draftItem_.distCustomValue = activeDistCustomVal_;
            draftItem_.angleRange = activeAngleRange_;
            draftItem_.angleUnit = activeAngleUnit_;
            draftItem_.angleDecimals = activeAngleDecimals_;
                    draftItem_.start = D2D1::Point2F(static_cast<float>(dragStartPt_.x), static_cast<float>(dragStartPt_.y));
                    float initEx = static_cast<float>(pt.x);
                    float initEy = static_cast<float>(pt.y);
                    const bool shiftDownNow = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (activeTool_ == ToolType::Pen || activeTool_ == ToolType::Highlighter ||
                        ((activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur || activeTool_ == ToolType::SmartErase) && maskBrushMode_)) {
                        draftItem_.points.push_back(draftItem_.start);
                        if (shiftDownNow) {
                            shiftLineActive_ = true;
                            shiftAnchorIdx_ = 0;
                        }
                        draftItem_.end = D2D1::Point2F(initEx, initEy);
                        draftItem_.points.push_back(draftItem_.end);
                    } else {
                        draftItem_.end = D2D1::Point2F(initEx, initEy);
                    }
                    hasDraft_ = true;
                    SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                                 MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
                }
            }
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
        } else if (!addingRegion_) {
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
                } else if (wmAngleHit_.right > wmAngleHit_.left && pointInRectF(pt, wmAngleHit_)) {
                    hoverSlider_ = ActiveSlider::WmAngle;
                } else if (wmOpacityHit_.right > wmOpacityHit_.left && pointInRectF(pt, wmOpacityHit_)) {
                    hoverSlider_ = ActiveSlider::WmOpacity;
                }
            }
            // 更新已有标注图元的悬停命中态（涂抹打码时不触发可选光标，保持专心连续涂抹）
            const int prevHover = hoverItem_;
            const bool paintingMask = (activeTool_ == ToolType::Mosaic || activeTool_ == ToolType::Blur || activeTool_ == ToolType::SmartErase) && maskBrushMode_;
            if (!paintingMask && hoverBtnIdx_ < 0 && hoverSlider_ == ActiveSlider::None && !textEditing_ && pointInSelection(pt)) {
                hoverItem_ = doc_.hitTest(D2D1::Point2F((float)pt.x, (float)pt.y));
            } else {
                hoverItem_ = -1;
            }
            if (selRegion_.isMulti() && activeTool_ == ToolType::None && hoverBtnIdx_ < 0 &&
                hoverSlider_ == ActiveSlider::None && hoverItem_ < 0 && !textEditing_) {
                hoverRegionIdx_ = selRegion_.hitTestSubRect(pt);
            } else {
                hoverRegionIdx_ = -1;
            }
            if (hoverItem_ != prevHover) {
                SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                             MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
            }
            if (hasSelection_ && ocrOverlay_.active()) {
                bool prevClsHov = origPreviewCloseHover_;
                origPreviewCloseHover_ = (origPreviewVisible_ && origPreviewCloseRect_.right > origPreviewCloseRect_.left &&
                                          pointInRectF(pt, origPreviewCloseRect_));
                float dpi = getDpiScaleForPoint(POINT{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top });
                D2D1_RECT_F selF = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                               (float)selRect_.right, (float)selRect_.bottom);
                if (ocrOverlay_.onMouseMove(pt, selF, dpi) || prevClsHov != origPreviewCloseHover_) {
                    SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                                 MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
                }
            }
        }

        requestRepaint();
        return 0;
    }

    case WM_LBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (draggingSlider_ != ActiveSlider::None) {
            ActiveSlider prevSl = draggingSlider_;
            draggingSlider_ = ActiveSlider::None;
            if (prevSl == ActiveSlider::SubSize && sliderUndoPushed_ &&
                selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size())) {
                auto& it = doc_.itemsMut()[selectedItem_];
                if (it.type == ToolType::SmartErase && !it.points.empty()) {
                    bakeSmartEraseForActiveCanvas(it);
                }
            }
            sliderUndoPushed_ = false;
            ReleaseCapture();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (origPreviewDragging_) {
            origPreviewDragging_ = false;
            ReleaseCapture();
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (ocrOverlayDragging_) {
            ocrOverlayDragging_ = false;
            ReleaseCapture();
            if (hasSelection_ && ocrOverlay_.active()) {
                float dpi = getDpiScaleForPoint(POINT{ pt.x + virtualBounds_.left, pt.y + virtualBounds_.top });
                D2D1_RECT_F selF = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                               (float)selRect_.right, (float)selRect_.bottom);
                OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
                ocrOverlay_.onLButtonUp(pt, selF, dpi, hwnd_, act);
                handleOcrOverlayAction(act);
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }
        if (distEditSelecting_) {
            distEditSelecting_ = false;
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
            if (hasSelection_) {
                clampSelection();
                selRegion_.setSingle(selRect_);
                syncSelectionBounds();
            }
        } else if (dragMode_ == DragMode::AddRegion) {
            // 仅接纳用户明确拖动拉出的新区域，绝不因误单击吞并整个底层窗口
            if (hasAddPreview_ && rectW(addPreviewRect_) >= 4 && rectH(addPreviewRect_) >= 4) {
                RECT added = addPreviewRect_;
                added.left   = std::clamp<int>(added.left, 0, screenImg_.width);
                added.top    = std::clamp<int>(added.top, 0, screenImg_.height);
                added.right  = std::clamp<int>(added.right, added.left, screenImg_.width);
                added.bottom = std::clamp<int>(added.bottom, added.top, screenImg_.height);
                if (selRegion_.addRect(added)) {
                    selectedRegionIdx_ = selRegion_.size() - 1;
                    syncSelectionBounds();
                }
            }
            addingRegion_ = false;
            hasAddPreview_ = false;
            addPreviewRect_ = {};
            hasHoverWin_ = false;
            hasAnimHover_ = false;
        } else if (dragMode_ == DragMode::PendingSelect) {
            if (pendingSelectIdx_ >= 0 && pendingSelectIdx_ < static_cast<int>(doc_.items().size())) {
                selectedItem_ = pendingSelectIdx_;
                hoverItem_ = selectedItem_;
                adoptSelectedTool(doc_.items()[selectedItem_].type, activeTool_,
                                  lastShapeTool_, lastBrushTool_, lastMaskTool_);
            }
            pendingSelectIdx_ = -1;
        } else if (dragMode_ == DragMode::MoveAnnotation) {
            if (movedAnnotation_ && selectedItem_ >= 0 && selectedItem_ < static_cast<int>(doc_.items().size())) {
                auto& it = doc_.itemsMut()[selectedItem_];
                if (it.type == ToolType::SmartErase) {
                    bakeSmartEraseForActiveCanvas(it);
                }
            }
        } else if (dragMode_ == DragMode::DrawAnnotation && hasDraft_) {
            float span = std::hypot(draftItem_.end.x - draftItem_.start.x, draftItem_.end.y - draftItem_.start.y);
            if (draftItem_.type == ToolType::Angle) {
                if (span >= 6.0f) {
                    // 角度两步绘制：第 1 步松手后保持草稿进入第 2 步（移动张开第二边，单击完成）
                    angleWaitingSecondArm_ = true;
                    draftItem_.angleEnd = draftItem_.end;
                } else {
                    angleWaitingSecondArm_ = false;
                    hasDraft_ = false;
                }
                selectedItem_ = -1;
                hoverItem_ = -1;
                shiftLineActive_ = false;
                shiftAnchorIdx_ = 0;
            } else {
                bool magDefaultClick = false;
                if (draftItem_.type == ToolType::Magnifier && span < 8.0f) {
                    magDefaultClick = true;
                    D2D1_POINT_2F c = draftItem_.start;
                    if (draftItem_.magnifierRect) {
                        draftItem_.start = D2D1::Point2F(c.x - 75.0f, c.y - 45.0f);
                        draftItem_.end   = D2D1::Point2F(c.x + 75.0f, c.y + 45.0f);
                        span = 150.0f;
                    } else {
                        const float defR = 56.0f;
                        draftItem_.start = D2D1::Point2F(c.x - defR, c.y - defR);
                        draftItem_.end   = D2D1::Point2F(c.x + defR, c.y + defR);
                        span = defR * 2.0f;
                    }
                }
                bool isMaskBrushDraft = (draftItem_.type == ToolType::Mosaic || draftItem_.type == ToolType::Blur || draftItem_.type == ToolType::SmartErase) &&
                                        !draftItem_.points.empty();
                bool singleDotMaskClick = isMaskBrushDraft && span < 3.0f && draftItem_.points.size() < 2;
                if (span >= 3.0f || draftItem_.points.size() >= 2 || isMaskBrushDraft) {
                    if (draftItem_.type == ToolType::SmartErase) {
                        bakeSmartEraseForActiveCanvas(draftItem_);
                    }
                    doc_.pushUndoSnapshot();
                    doc_.add(std::move(draftItem_));
                    if (magDefaultClick || singleDotMaskClick) {
                        lastClickAddedItem_ = true;
                    }
                }
                selectedItem_ = -1;
                hoverItem_ = -1;
                shiftLineActive_ = false;
                shiftAnchorIdx_ = 0;
                hasDraft_ = false;
            }
        }
        const DragMode finishedMode = dragMode_;
        if (dragMode_ != DragMode::None) {
            dragMode_ = DragMode::None;
            resizeHandle_ = -1;
            angleDragHandle_ = -1;
            distDragHandle_ = -1;
            cornerDragIdx_ = -1;
            triAnchorIdx_ = -1;
            triSegIdx_ = -1;
            triSegPendingAdd_ = false;
            ReleaseCapture();
            if (finishedMode == DragMode::PendingSelect || finishedMode == DragMode::DrawAnnotation ||
                finishedMode == DragMode::AddRegion) {
                SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                             MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
            }
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
        // 参照 sniplite ocr_follow()：选区移动或缩放结束后，先精准贴齐面板最终位置与高度，若选区变化则自动重识别
        // 已合并图仅移动位置而不改变图内容，只需同步跟随面板位置，不重复触发 OCR
        if ((finishedMode == DragMode::MoveSelection || finishedMode == DragMode::ResizeSelection) &&
            hasSelection_) {
            if (isOcrResultPanelOpen()) {
                ocrPanelSyncPending_ = false;
                repositionOcrResultPanel(selRectScreen(), false);
                if (!mergedMode_ && !EqualRect(&selRect_, &lastOcrSelRect_)) {
                    if (isOcrResultPanelTranslateMode()) triggerTranslate(true);
                    else triggerOcr(true);
                }
            } else if (!mergedMode_ && ocrOverlay_.active() && !EqualRect(&selRect_, &lastOcrSelRect_)) {
                if (ocrOverlay_.isTranslateMode()) triggerTranslate(true);
                else triggerOcr(true);
            }
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (reinterpret_cast<HWND>(lp) != hwnd_) {
            if (dragMode_ != DragMode::None || hasDraft_ || origPreviewDragging_ || ocrOverlayDragging_ ||
                draggingSlider_ != ActiveSlider::None || textSelecting_ || textMovingBox_ || textResizingBox_ ||
                movingAllRegions_ || lineAnchorIdx_ >= 0 || lineSegIdx_ >= 0 || pendingSelectIdx_ >= 0) {
                dragMode_ = DragMode::None;
                hasDraft_ = false;
                shiftLineActive_ = false;
                shiftAnchorIdx_ = 0;
                resizeHandle_ = -1;
                angleDragHandle_ = -1;
                distDragHandle_ = -1;
                cornerDragIdx_ = -1;
                cornerDragShift_ = false;
                triAnchorIdx_ = -1;
                triSegIdx_ = -1;
                triSegPendingAdd_ = false;
                lineAnchorIdx_ = -1;
                lineSegIdx_ = -1;
                lineSegPendingAdd_ = false;
                pendingSelectIdx_ = -1;
                movingAllRegions_ = false;
                draggingSlider_ = ActiveSlider::None;
                sliderUndoPushed_ = false;
                textSelecting_ = false;
                textMovingBox_ = false;
                textResizingBox_ = false;
                origPreviewDragging_ = false;
                ocrOverlayDragging_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
        }
        return 0;

    case WM_LBUTTONDBLCLK: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        // 工具条可能悬浮在选区内部（如全屏截图时），先拦截工具条/滑块/原图浮窗，避免连点按钮误触发双击复制
        if (hasSelection_ && !addingRegion_) {
            if (const auto* btn = hitTestToolbar(pt)) {
                handleButtonClick(btn->id);
                return 0;
            }
            if ((subSliderHit_.right > subSliderHit_.left && pointInRectF(pt, subSliderHit_)) ||
                (outlineSliderHit_.right > outlineSliderHit_.left && pointInRectF(pt, outlineSliderHit_)) ||
                (wmAngleHit_.right > wmAngleHit_.left && pointInRectF(pt, wmAngleHit_)) ||
                (wmOpacityHit_.right > wmOpacityHit_.left && pointInRectF(pt, wmOpacityHit_)) ||
                pointInRectF(pt, mainBarRect_) ||
                (subBarRect_.right > subBarRect_.left && pointInRectF(pt, subBarRect_)) ||
                (outlineBarRect_.right > outlineBarRect_.left && pointInRectF(pt, outlineBarRect_)) ||
                (origPreviewVisible_ && pointInRectF(pt, origPreviewCardRect_))) {
                return 0;
            }
        }
        if (hasSelection_ && ocrOverlay_.active()) {
            D2D1_RECT_F selF = D2D1::RectF((float)selRect_.left, (float)selRect_.top,
                                           (float)selRect_.right, (float)selRect_.bottom);
            if (ocrOverlay_.onLButtonDblClk(pt, selF)) {
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        if (distEditing_ && !distEditInBar_ && distEditIdx_ >= 0 &&
            distEditIdx_ < static_cast<int>(doc_.items().size()) &&
            doc_.items()[distEditIdx_].type == ToolType::Distance) {
            const auto& item = doc_.items()[distEditIdx_];
            std::wstring lbl = distEditBuf_ + L" " + distanceUnitLabel(item.distUnit);
            D2D1_RECT_F rc = AnnotationDocument::distanceLabelRect(item.start, item.end, item.strokeWidth, lbl, 1.0f);
            if (pointInRectF(pt, rc)) {
                distEditAnchor_ = 0;
                distEditCaret_ = distEditBuf_.size();
                caretVisible_ = true;
                SetTimer(hwnd_, kTimerCaret, 530, nullptr);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
        }
        if (wmEditing_ || distEditing_ || angleWaitingSecondArm_) {
            return 0;
        }
        if (textEditing_) {
            // 仅当本次双击的第 1 下才刚在空白处点出空文本框时，视为双击复制到剪贴板；正在打字或编辑已有文字绝不误关
            if (lastClickStartedEmptyText_ && textBuf_.empty() && imeCompStr_.empty() &&
                !addingRegion_ && hasSelection_ && pointInSelection(pt)) {
                lastClickStartedEmptyText_ = false;
                commitTextEdit(false);
                finishCopyAndClose();
            }
            return 0;
        }
        if (!addingRegion_ && hasSelection_ && pointInSelection(pt)) {
            if (lastClickAddedItem_) {
                doc_.undo();
                lastClickAddedItem_ = false;
                selectedItem_ = -1;
                hoverItem_ = -1;
            }
            int hit = doc_.hitTest(D2D1::Point2F((float)pt.x, (float)pt.y));
            if (hit >= 0 && doc_.items()[hit].type == ToolType::Text) {
                beginTextEdit(pt, hit);
                return 0;
            }
            if (hit >= 0 && doc_.items()[hit].type == ToolType::Distance) {
                beginDistEdit(hit, false);
                return 0;
            }
            finishCopyAndClose();
            return 0;
        }
        return 0;
    }

    case WM_RBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (addingRegion_) {
            cancelAddRegion();
            return 0;
        }
        if (angleWaitingSecondArm_) {
            angleWaitingSecondArm_ = false;
            hasDraft_ = false;
            InvalidateRect(hwnd_, nullptr, FALSE);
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
        if (hasSelection_ && pointInSelection(pt)) {
            if (activeTool_ != ToolType::None) {
                activeTool_ = ToolType::None;
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (ocrOverlay_.active()) {
                ocrOverlay_.clear();
                ocrOverlayDragging_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
            } else {
                // 选区内部右键退回重新框选，同步收起 OCR/翻译面板
                closeOcrResultPanel();
                ocrOverlay_.clear();
                ocrOverlayDragging_ = false;
                hasSelection_ = false;
                selRegion_.clear();
                clearMergedState();
                selectedRegionIdx_ = -1;
                hoverRegionIdx_ = -1;
                doc_.clear();
                selectedItem_ = -1;
                hoverChain_.clear();   // 清链后下一次必定回最细一级（链不同 → 索引归零）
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

        if (wmEditing_) {
            handleWmEditKey(wp, ctrl, shift);
            return 0;
        }
        if (distEditing_) {
            handleDistEditKey(wp, ctrl, shift);
            return 0;
        }
        if (wp == VK_ESCAPE) {
            if (addingRegion_) {
                cancelAddRegion();
                return 0;
            }
            if (angleWaitingSecondArm_) {
                angleWaitingSecondArm_ = false;
                hasDraft_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (textEditing_) { commitTextEdit(true); return 0; }
            if (ocrOverlay_.active()) {
                ocrOverlay_.clear();
                ocrOverlayDragging_ = false;
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            close();
            return 0;
        }
        if (!textEditing_ && ocrOverlay_.active()) {
            OcrOverlayLayer::Action act = OcrOverlayLayer::Action::None;
            if (ocrOverlay_.onKeyDown(wp, ctrl, hwnd_, act)) {
                handleOcrOverlayAction(act);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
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
        const bool magVisible = !hasSelection_ || addingRegion_ || dragMode_ == DragMode::NewSelection || dragMode_ == DragMode::ResizeSelection;
        if (!hasSelection_ && dragMode_ == DragMode::None && wp == VK_TAB && hoverChain_.size() > 1) {
            const int n = static_cast<int>(hoverChain_.size());
            const int next = hoverChainIdx_ + (shift ? -1 : 1);
            if (next < 0 || next >= n) return 0;   // 到头停，不再循环回弹
            hoverChainIdx_ = next;
            // 智能选区保留缓动动画；普通选区维持原本 0 动画的瞬切手感
            applyHoverTarget(hoverChain_[static_cast<size_t>(hoverChainIdx_)], !smartSelectEnabled_);
            requestRepaint();
            return 0;
        }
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
        if (hasSelection_ && !addingRegion_) {
            if (wp == VK_RETURN) { finishCopyAndClose(); return 0; }
            if (ctrl && wp == 'Z') { doc_.undo(); selectedItem_ = -1; wheelUndoItem_ = -2; InvalidateRect(hwnd_, nullptr, FALSE); return 0; }
            if (wp == VK_DELETE || wp == VK_BACK) {
                if (selectedItem_ >= 0) {
                    doc_.removeAt(selectedItem_);
                    selectedItem_ = -1;
                    hoverItem_ = -1;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                if (deleteSelectedSubRegion()) {
                    return 0;
                }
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
