#pragma once
#include "annotation.h"
#include "capture.h"
#include "smart_selector.h"
#include "ocr_engine.h"
#include "ocr_overlay_layer.h"

namespace yg {

struct OverlayCallbacks {
    std::function<void(const ImageBuffer& img, POINT screenPos)> onPin;
    std::function<void(RECT screenRect)> onStartScroll;
    std::function<void(const ImageBuffer& img, const std::wstring& tag,
                       const std::wstring& ocrText, const std::wstring& transText)> onRecordHistory;
    std::function<void(const wchar_t* title, const wchar_t* body)> onNotify;
    std::function<void()> onClosed;
};

class OverlayWindow {
public:
    ~OverlayWindow();

    bool start(HINSTANCE hInst, HWND ownerMsgHwnd, OverlayCallbacks cb);
    void close();
    void destroy();
    // 空闲待机时释放全屏 RenderTarget 与后台智能选区线程（保留隐藏窗口壳，下次呼出自动按需重建）
    void releaseIdleResources();
    // 截屏界面已打开且已存在选区时，再次按下全局截图快捷键直接进入“添加截图区域”模式
    void triggerAddRegionByHotkey();
    bool isOpen() const { return open_; }

private:
    enum class DragMode {
        None,
        NewSelection,
        AddRegion,
        MoveSelection,
        ResizeSelection,
        DrawAnnotation,
        PendingSelect,
        MoveAnnotation,
        ResizeTextAnnotation,
        DragAngleHandle,
    };

    enum class ActionId {
        GroupShape, GroupBrush, GroupMask,
        ToolRect, ToolEllipse, ToolTriangle, ToolLine, ToolArrow, ToolDistance, ToolAngle, ToolPen, ToolHighlighter,
        ToolMosaic, ToolBlur, ToolSmartErase, MaskBrush, MaskRect, ToolMagnifier, MagCircle, MagRect, ToolStep, ToolText, ToolWatermark,
        Undo, Redo, Ocr, Translate, QrScan, AddRegion, ScrollCapture, Pin, Save, Cancel, CopyOk,
        TextFont, TextBold, TextItalic, TextOutline,
        Color0, Color1, Color2, Color3, Color4, Color5, Color6, CustomColor,
        OutlineColor0, OutlineColor1, OutlineColor2, OutlineColor3,
        OutlineColor4, OutlineColor5, OutlineColor6, OutlineCustomColor,
        DistCustom, DistUnitMm, DistUnitCm, DistUnitM, DistUnitKm, DistUnitMore, DistDecimals,
        Angle360, Angle180, AngleDeg, AngleRad, AngleDecimals,
        WatermarkText, WatermarkClear,
    };

    enum class ActiveSlider {
        None,
        SubSize,
        OutlineWidth,
        WmAngle,
        WmOpacity,
    };

    struct BarButton {
        ActionId id;
        D2D1_RECT_F rect;
        const wchar_t* tip;
        uint32_t colorRgb = 0;
    };

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool ensureRenderTarget();
    void discardRenderTarget();
    void render();
    void drawMagnifier(float dpi);
    void drawSelectionChrome(float dpi);
    void drawToolbar(float dpi);
    void drawToolIcon(ActionId id, const D2D1_RECT_F& rc, D2D1_COLOR_F color, float dpi);
    void layoutToolbars(float dpi);

    int hitTestResizeHandle(POINT pt, float dpi) const; // 0..7 or -1
    const BarButton* hitTestToolbar(POINT pt) const;
    void updateHoverWindow(POINT pt);
    void applyHoverTarget(const RECT& target, bool instant = false);
    void stepHoverAnim();
    void cycleHoverLevel(int step);
    void clampSelection();
    void syncSelectionBounds();
    bool pointInSelection(POINT pt) const;
    void beginAddRegion();
    void cancelAddRegion();
    bool deleteSelectedSubRegion();
    bool commitMultiRegionsToMerged();
    void clearMergedState();
    bool ensureMergedBitmap();
    ImageBuffer composeActiveOutput() const;
    void bakeSmartEraseForActiveCanvas(Annotation& item) const;

    void handleButtonClick(ActionId id);
    bool pickCustomColor(uint32_t initialRgb, uint32_t& outRgb);
    void applySubSliderFromX(float x);
    void applyOutlineWidthFromX(float x);
    void applyWmAngleFromX(float x);
    void applyWmOpacityFromX(float x);
    int findWatermarkItem() const;
    int ensureWatermarkItem(bool pushUndo);
    void syncWatermarkToDoc();
    void beginWmTextEdit();
    void commitWmTextEdit(bool apply);
    bool deleteWmSelection();
    bool handleWmEditKey(WPARAM wp, bool ctrl, bool shift);
    bool handleWmEditChar(wchar_t ch);
    void insertWmEditText(const std::wstring& s);
    void triggerOcr(bool fromFollow = false);
    void triggerTranslate(bool fromFollow = false);
    void handleOcrOverlayAction(OcrOverlayLayer::Action act);
    void layoutOrigPreview(float dpi);
    void drawOrigPreview(float dpi);
    RECT selRectScreen() const;
    void triggerQrScan();
    void finishScrollCapture();
    void finishCopyAndClose();
    void finishPinAndClose();
    void finishSaveAndClose();

    void beginTextEdit(POINT pt, int existingIdx = -1);
    void commitTextEdit(bool keep);
    void updateTextCaret();
    void measureActiveText(D2D1_RECT_F& outBox, D2D1_POINT_2F& outCaret, float& outLineH) const;
    size_t hitTestActiveTextPos(POINT pt) const;
    bool deleteActiveTextSelection();
    void insertActiveText(const std::wstring& s);
    void drawActiveTextEdit(float dpi);

    void beginDistEdit(int itemIdx, bool inBar);
    void commitDistEdit(bool apply);
    bool deleteDistSelection();
    bool handleDistEditKey(WPARAM wp, bool ctrl, bool shift);
    bool handleDistEditChar(wchar_t ch);

    HINSTANCE hInst_ = nullptr;
    HWND ownerMsgHwnd_ = nullptr;
    HWND hwnd_ = nullptr;
    bool open_ = false;
    RECT rtBounds_{};
    OverlayCallbacks cb_;

    RECT virtualBounds_{};
    ImageBuffer screenImg_;
    std::vector<WindowCandidate> windows_;

    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<ID2D1Bitmap> screenBmp_;

    bool hasSelection_ = false;
    RECT selRect_{};
    SelectionRegion selRegion_;
    bool mergedMode_ = false;
    bool mergedHasAlpha_ = false;
    ImageBuffer mergedImg_;
    ComPtr<ID2D1Bitmap> mergedBmp_;
    SelectionRegion mergedLocalRegion_;
    RECT preMergeBounds_{};
    bool addingRegion_ = false;
    bool hasAddPreview_ = false;
    RECT addPreviewRect_{};
    int selectedRegionIdx_ = -1;
    int hoverRegionIdx_ = -1;
    std::vector<RECT> dragStartRegions_;
    bool movingAllRegions_ = false;
    RECT hoverWinRect_{};
    bool hasHoverWin_ = false;

    // 三层融合智能选区（顶层/子 HWND + UIA 异步树 + 视觉补盲）与平滑缓动动画
    bool smartSelectEnabled_ = false;
    SmartSelector smartSelector_;
    std::vector<RECT> hoverChain_;
    int hoverChainIdx_ = 0;
    uint32_t smartQuerySeq_ = 0;
    bool hoverLevelManual_ = false;
    D2D1_RECT_F animHoverRect_{};
    bool hasAnimHover_ = false;

    DragMode dragMode_ = DragMode::None;
    int resizeHandle_ = -1;
    POINT dragStartPt_{};
    POINT lastMousePt_{};
    RECT dragStartSel_{};

    AnnotationDocument doc_;
    ToolType activeTool_ = ToolType::None;
    ToolType lastShapeTool_ = ToolType::Rect;
    ToolType lastBrushTool_ = ToolType::Pen;
    ToolType lastMaskTool_  = ToolType::Mosaic;
    bool maskBrushMode_ = true; // 马赛克/模糊默认采用画笔自由涂抹，可随时切回矩形框选
    bool magnifierRectMode_ = false; // 放大镜形态：false=圆形, true=方形框选
    bool colorPickerRgb_ = false; // 取色放大镜格式：false=HEX, true=RGB（按 Shift 切换）
    Annotation draftItem_;
    bool hasDraft_ = false;
    int selectedItem_ = -1;
    int hoverItem_ = -1;
    int pendingSelectIdx_ = -1;
    bool movedAnnotation_ = false;
    bool shiftLineActive_ = false;
    size_t shiftAnchorIdx_ = 0;

    uint32_t activeColor_ = 0xEF4444;
    float activeStrokeWidth_ = 4.0f;
    float activeZoom_ = 2.0f;
    DistanceUnit activeDistUnit_ = DistanceUnit::Mm;
    int activeDistDecimals_ = 2;
    bool activeDistHasCustom_ = false;
    double activeDistCustomVal_ = 0.0;
    AngleRange activeAngleRange_ = AngleRange::Deg180;
    AngleUnit activeAngleUnit_ = AngleUnit::Degree;
    int activeAngleDecimals_ = 0;
    bool angleWaitingSecondArm_ = false;
    int angleDragHandle_ = -1;
    float activeFontSize_ = 24.0f;
    std::wstring activeFontFamily_ = L"Microsoft YaHei UI";
    bool activeBold_ = true;
    bool activeItalic_ = false;
    bool activeOutline_ = false;
    uint32_t activeOutlineColor_ = 0xFFFFFF;
    float activeOutlineWidth_ = 3.0f;
    // 水印默认与当前属性（一键满铺，支持颜色/角度/透明度/字体/字号/自定义文字）
    std::wstring activeWmText_ = L"YGShot";
    uint32_t activeWmColor_ = 0x64748B;
    std::wstring activeWmFontFamily_ = L"Microsoft YaHei UI";
    float activeWmFontSize_ = 26.0f;
    float activeWmAngle_ = -30.0f;   // -180..180
    float activeWmOpacity_ = 0.25f;  // 0.05..1.0
    COLORREF customColors_[16]{};

    std::vector<BarButton> mainButtons_;
    std::vector<BarButton> subButtons_;
    std::vector<BarButton> outlineButtons_;
    D2D1_RECT_F mainBarRect_{};
    D2D1_RECT_F subBarRect_{};
    D2D1_RECT_F outlineBarRect_{};
    D2D1_RECT_F subSliderTrack_{};
    D2D1_RECT_F subSliderHit_{};
    bool subSliderIsFont_ = false;
    bool subSliderIsMask_ = false;
    bool subSliderIsZoom_ = false;
    bool thirdBarIsDist_ = false;
    bool thirdBarIsAngle_ = false;
    bool thirdBarIsWm_ = false;
    D2D1_RECT_F outlineSliderTrack_{};
    D2D1_RECT_F outlineSliderHit_{};
    D2D1_RECT_F wmAngleTrack_{};
    D2D1_RECT_F wmAngleHit_{};
    D2D1_RECT_F wmOpacityTrack_{};
    D2D1_RECT_F wmOpacityHit_{};
    ActiveSlider draggingSlider_ = ActiveSlider::None;
    ActiveSlider hoverSlider_ = ActiveSlider::None;
    bool sliderUndoPushed_ = false;
    int hoverBtnIdx_ = -1;
    int hoverBarIdx_ = 0; // 0=main, 1=sub, 2=outline

    // 无框直绘文本编辑（支持鼠标拖拽选字、方向键光标、Ctrl+A/C/X/V、拖框移动与拉大拉小）
    bool textEditing_ = false;
    std::wstring textBuf_;
    std::wstring imeCompStr_;
    size_t textCaret_ = 0;
    size_t textAnchor_ = 0;
    bool textSelecting_ = false;
    bool textMovingBox_ = false;
    bool textResizingBox_ = false;
    float resizeStartFontSize_ = 24.0f;
    float resizeStartBaseH_ = 32.0f;
    D2D1_POINT_2F textPos_{};
    float textFontSize_ = 24.0f;
    std::wstring textFontFamily_ = L"Microsoft YaHei UI";
    uint32_t textColor_ = 0xEF4444;
    bool textBold_ = true;
    bool textItalic_ = false;
    bool textOutline_ = false;
    uint32_t textOutlineColor_ = 0xFFFFFF;
    float textOutlineWidth_ = 3.0f;
    int editingTextIdx_ = -1;
    bool caretVisible_ = true;
    HIMC savedImc_ = nullptr;

    // 距离数值原位直改（双击画面标注原位改 / 单击工具条数值格原位改，与文字编辑同套选区与光标手感）
    bool distEditing_ = false;
    bool distEditInBar_ = false;
    int distEditIdx_ = -1;
    std::wstring distEditBuf_;
    size_t distEditCaret_ = 0;
    size_t distEditAnchor_ = 0;
    bool distEditSelecting_ = false;

    // 水印文字内联编辑状态（支持中文 IME 与选区操作）
    bool wmEditing_ = false;
    std::wstring wmEditBuf_;
    std::wstring wmPrevText_;
    std::wstring wmImeComp_;
    size_t wmEditCaret_ = 0;
    size_t wmEditAnchor_ = 0;

    // 顶部提示气泡（例如已复制色值）
    std::wstring toastText_;
    ULONGLONG toastUntil_ = 0;

    // 异步 OCR 与离线翻译状态（顺带缓存识别/译文文本，截图完成时自动写入历史检索索引）
    bool ocrBusy_ = false;
    uint32_t ocrSeq_ = 0;
    bool translateBusy_ = false;
    uint32_t translateSeq_ = 0;
    bool ocrPanelSyncPending_ = false;
    RECT lastOcrSelRect_{};
    std::wstring lastOcrText_;
    std::wstring lastTransText_;

    // 原图沉浸式 OCR / 翻译覆盖层（不烧录进导出图片，支持划词复制文本与一键切到侧边面板）
    OcrOverlayLayer ocrOverlay_;
    ImageBuffer lastOcrCrop_;
    bool ocrOverlayReqMode_ = false;
    bool transOverlayReqMode_ = false;
    bool ocrOverlayDragging_ = false;
    std::wstring lastTransDir_;
    std::wstring lastTransBilingual_;
    std::wstring lastTransTable_;
    size_t lastTransLineCount_ = 0;
    double lastTransMs_ = 0.0;

    // 原图覆盖模式下的旁侧「原图对照」预览卡（零拷贝复用 screenBmp_，可拖拽挪位/点 ✕ 收起）
    bool origPreviewVisible_ = false;
    bool origPreviewCustomPos_ = false;
    bool origPreviewDragging_ = false;
    POINT origPreviewDragOffset_{};
    D2D1_RECT_F origPreviewCardRect_{};
    D2D1_RECT_F origPreviewImgRect_{};
    D2D1_RECT_F origPreviewCloseRect_{};
    bool origPreviewCloseHover_ = false;
};

} // namespace yg
