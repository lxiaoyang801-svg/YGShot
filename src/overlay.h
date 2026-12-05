#pragma once
#include "annotation.h"
#include "capture.h"
#include "ocr_engine.h"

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
    bool isOpen() const { return open_; }

private:
    enum class DragMode {
        None,
        NewSelection,
        MoveSelection,
        ResizeSelection,
        DrawAnnotation,
        MoveAnnotation,
        ResizeTextAnnotation,
    };

    enum class ActionId {
        GroupShape, GroupBrush, GroupMask,
        ToolRect, ToolEllipse, ToolLine, ToolArrow, ToolPen, ToolHighlighter,
        ToolMosaic, ToolBlur, MaskBrush, MaskRect, ToolMagnifier, ToolStep, ToolText,
        Undo, Redo, Ocr, Translate, QrScan, ScrollCapture, Pin, Save, Cancel, CopyOk,
        TextFont, TextBold, TextItalic, TextOutline,
        Color0, Color1, Color2, Color3, Color4, Color5, Color6, CustomColor,
        OutlineColor0, OutlineColor1, OutlineColor2, OutlineColor3,
        OutlineColor4, OutlineColor5, OutlineColor6, OutlineCustomColor,
    };

    enum class ActiveSlider {
        None,
        SubSize,
        OutlineWidth,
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
    void clampSelection();

    void handleButtonClick(ActionId id);
    bool pickCustomColor(uint32_t initialRgb, uint32_t& outRgb);
    void applySubSliderFromX(float x);
    void applyOutlineWidthFromX(float x);
    void triggerOcr(bool fromFollow = false);
    void triggerTranslate(bool fromFollow = false);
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
    RECT hoverWinRect_{};
    bool hasHoverWin_ = false;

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
    bool colorPickerRgb_ = false; // 取色放大镜格式：false=HEX, true=RGB（按 Shift 切换）
    Annotation draftItem_;
    bool hasDraft_ = false;
    int selectedItem_ = -1;
    int hoverItem_ = -1;
    bool movedAnnotation_ = false;

    uint32_t activeColor_ = 0xEF4444;
    float activeStrokeWidth_ = 4.0f;
    float activeZoom_ = 2.0f;
    float activeFontSize_ = 24.0f;
    std::wstring activeFontFamily_ = L"Microsoft YaHei UI";
    bool activeBold_ = true;
    bool activeItalic_ = false;
    bool activeOutline_ = false;
    uint32_t activeOutlineColor_ = 0xFFFFFF;
    float activeOutlineWidth_ = 3.0f;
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
    D2D1_RECT_F outlineSliderTrack_{};
    D2D1_RECT_F outlineSliderHit_{};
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
};

} // namespace yg
