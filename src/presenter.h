#pragma once
#include "common.h"

namespace yg {

// 全屏实时演示画布（F4 唤起）：
// 支持穿透(Tab)、激光笔、形状组(矩形/椭圆/箭头)、画笔组(画笔/荧光笔)、遮挡组(马赛克/高斯模糊)、
// 序号步骤(①)、多行文字(T，支持IME/回车换行/字号/粗斜体/描边/自选色)、聚光灯(Esc返回)、
// 透明/白板/黑板、点击波纹、按键OSD、7预设色+自选颜色色环、SnowAir风格拖动条与Undo/Redo
class PresenterSession {
public:
    PresenterSession();
    ~PresenterSession();

    bool start(HINSTANCE hInst, std::function<void()> onClosed = nullptr);
    void stop();
    bool isActive() const { return active_; }

private:
    enum class Tool {
        Laser,
        Rect,
        Ellipse,
        Line,
        Arrow,
        Pen,
        Highlighter,
        Mosaic,
        Blur,
        Magnifier,
        Step,
        Text,
        Spotlight,
    };

    enum class BoardMode { Transparent, White, Black };

    struct PresItem {
        Tool tool = Tool::Pen;
        uint32_t colorRgb = 0xEF4444;
        float width = 4.0f;
        float zoom = 2.0f; // 放大镜专用倍率 (1.5x ~ 4.0x)
        D2D1_POINT_2F start{};
        D2D1_POINT_2F end{};
        std::vector<D2D1_POINT_2F> pts;
        // 序号步骤专用
        int stepNumber = 1;
        // 多行文字专用
        std::wstring text;
        std::wstring fontFamily = L"Microsoft YaHei UI";
        float fontSize = 26.0f;
        bool bold = true;
        bool italic = false;
        bool outline = false;
        uint32_t outlineColorRgb = 0xFFFFFF;
        float outlineWidth = 3.0f;
        // 马赛克/高斯模糊专用局部处理后像素块（BGRA 32bpp）及在画布上的左上角原点与缩放比
        ImageBuffer maskImg;
        D2D1_POINT_2F maskOrigin{ 0.0f, 0.0f };
        float maskScaleX = 1.0f;
        float maskScaleY = 1.0f;
    };

    struct LaserPoint {
        D2D1_POINT_2F pt{};
        ULONGLONG tickMs = 0;
    };

    struct Ripple {
        D2D1_POINT_2F pt{};
        uint32_t colorRgb = 0x38BDF8;
        ULONGLONG startMs = 0;
    };

    enum MainBtnId {
        MbPass = 0,
        MbLaser,
        MbGroupShape,
        MbGroupBrush,
        MbGroupMask,
        MbMagnifier,
        MbStep,
        MbText,
        MbSpotlight,
        MbBoard,
        MbRipple,
        MbKeyOsd,
        MbUndo,
        MbRedo,
        MbClear,
        MbExit,
        MbCount
    };

    enum class SubBtnId {
        ToolRect, ToolEllipse, ToolLine, ToolArrow,
        ToolPen, ToolHighlighter,
        ToolMosaic, ToolBlur, MaskBrush, MaskRect,
        TextFont, TextBold, TextItalic, TextOutline,
        Color0, Color1, Color2, Color3, Color4, Color5, Color6, CustomColor,
        OutlineColor0, OutlineColor1, OutlineColor2, OutlineColor3,
        OutlineColor4, OutlineColor5, OutlineColor6, OutlineCustomColor,
    };

    struct SubBtn {
        SubBtnId id;
        RECT rc{};
        const wchar_t* tip = L"";
        uint32_t rgb = 0;
    };

    static LRESULT CALLBACK canvasWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK barWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK subBarWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK outlineBarWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK mouseHookProc(int nCode, WPARAM wp, LPARAM lp);
    static LRESULT CALLBACK keyHookProc(int nCode, WPARAM wp, LPARAM lp);

    LRESULT handleCanvasMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleBarMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleSubBarMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handleOutlineBarMsg(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    bool ensureSurface();
    bool initGpuSurface();
    void releaseSurface();
    ID2D1RenderTarget* activeCanvasRt() const;
    void setCanvasHiddenForCapture(bool hidden);
    void applyClickThroughStyle();
    void renderCanvas();
    void drawBar(HDC dc);
    void layoutSubBar();
    void drawSubBar(HDC dc);
    void layoutOutlineBar();
    void drawOutlineBar(HDC dc);
    void applySubSliderFromX(int x);
    void applyOutlineSliderFromX(int x);
    bool pickCustomColor(uint32_t initialRgb, uint32_t& outRgb);
    bool pickFontFamily(const std::wstring& currentFamily, POINT screenPt, std::wstring& outFamily,
                        const RECT* excludeScreenRect = nullptr);
    void buildMaskPatch(PresItem& item);
    void ensureDesktopSnap();
    int nextStepNumber() const;
    D2D1_RECT_F boundsOfItem(const PresItem& it) const;
    int hitTestItem(POINT localPt) const;
    int hitTextItem(POINT localPt) const;
    void moveItem(int idx, float dx, float dy);
    void deleteSelectedItem();
    void beginTextEdit(POINT localPt, int editIdx = -1);
    void commitTextEdit(bool save);
    bool deleteActiveTextSelection();
    void insertActiveText(const std::wstring& s);
    void updateImePos();
    void measureActiveTextBounds(D2D1_RECT_F& outTextRc, D2D1_RECT_F& outOuterRc) const;
    size_t hitTestActiveTextPos(POINT localPt) const;
    D2D1_RECT_F activeTextEditRect() const;

    RECT mainButtonRect(int idx) const;
    int hitMainButton(POINT pt) const;
    int hitSubButton(POINT pt) const;
    int hitOutlineButton(POINT pt) const;
    void onMainButtonClick(int idx);
    void onSubButtonClick(SubBtnId id);
    void onAnimTick();
    void pushRipple(POINT screenPt, bool rightBtn);
    void pushKeyOsd(DWORD vkCode);
    void pushUndo();
    int px(float v) const { return static_cast<int>(std::lround(v * dpi_)); }

    HINSTANCE hInst_ = nullptr;
    std::function<void()> onClosed_;
    bool active_ = false;

    RECT virtualBounds_{};
    RECT primaryMon_{};
    float dpi_ = 1.0f;

    HWND canvasHwnd_ = nullptr;
    HWND barHwnd_ = nullptr;
    HWND subBarHwnd_ = nullptr;
    HWND outlineBarHwnd_ = nullptr;
    int barW_ = 0;
    int barH_ = 0;
    int subBarW_ = 0;
    int subBarH_ = 0;
    int outlineBarW_ = 0;
    int outlineBarH_ = 0;
    int hoverMain_ = -1;
    int downMain_ = -1;
    int hoverSub_ = -1;
    int downSub_ = -1;
    int hoverOutline_ = -1;
    int downOutline_ = -1;
    bool hoverSlider_ = false;
    bool draggingSlider_ = false;
    bool hoverOutlineSlider_ = false;
    bool draggingOutlineSlider_ = false;
    bool sliderUndoPushed_ = false;
    std::vector<SubBtn> subBtns_;
    std::vector<SubBtn> outlineBtns_;
    RECT subSliderTrack_{};
    RECT subSliderHit_{};
    RECT outlineSliderTrack_{};
    RECT outlineSliderHit_{};

    struct GpuCanvas;
    std::unique_ptr<GpuCanvas> gpu_;
    bool useGpuCanvas_ = false;
    bool gpuFallbackActive_ = false;

    HDC memDc_ = nullptr;
    HBITMAP memBmp_ = nullptr;
    HGDIOBJ oldBmp_ = nullptr;
    ComPtr<ID2D1DCRenderTarget> dcRt_;
    ComPtr<ID2D1DCRenderTarget> uiRt_;
    ComPtr<ID2D1StrokeStyle> roundStyle_;
    ComPtr<ID2D1StrokeStyle> dashStyle_;
    ImageBuffer desktopSnap_;
    ComPtr<ID2D1Bitmap> desktopSnapBmp_;
    ComPtr<ID2D1BitmapBrush> desktopSnapBrush_;
    bool desktopSnapDirty_ = true;
    ULONGLONG lastDragRenderMs_ = 0;

    HHOOK mouseHook_ = nullptr;
    HHOOK keyHook_ = nullptr;

    Tool tool_ = Tool::Laser;
    Tool prevTool_ = Tool::Laser;
    Tool lastShapeTool_ = Tool::Arrow;
    Tool lastBrushTool_ = Tool::Pen;
    Tool lastMaskTool_  = Tool::Mosaic;
    bool maskBrushMode_ = true; // 马赛克/模糊默认使用画笔自由涂抹，可切回矩形框选
    BoardMode board_ = BoardMode::Transparent;
    bool clickThrough_ = false;
    bool showRipple_ = true;
    bool showKeyOsd_ = true;

    uint32_t activeColor_ = 0xEF4444;
    float activeStrokeW_ = 4.0f;  // 1..20
    float activeZoom_ = 2.0f;     // 1.5..4.0
    float laserWidth_ = 6.0f;     // 2..16
    float spotlightRadius_ = 150.0f; // 70..380 (逻辑值 * dpi_)
    float activeFontSize_ = 26.0f; // 12..120
    std::wstring activeFontFamily_ = L"Microsoft YaHei UI";
    bool activeBold_ = true;
    bool activeItalic_ = false;
    bool activeOutline_ = false;
    uint32_t activeOutlineColor_ = 0xFFFFFF;
    float activeOutlineWidth_ = 3.0f;
    COLORREF customColors_[16]{};
    POINT cursorLocal_{};

    // 无框直绘多行文字编辑状态
    bool textEditing_ = false;
    int textEditIdx_ = -1;
    D2D1_POINT_2F textPos_{};
    std::wstring textBuf_;
    size_t textCaret_ = 0;
    size_t textAnchor_ = 0;
    ULONGLONG textBlinkBase_ = 0;
    bool textSelecting_ = false;
    bool textDraggingBox_ = false;
    bool textResizingBox_ = false;
    POINT textDragLast_{};

    bool drawing_ = false;
    PresItem draftItem_;
    int selectedItem_ = -1;
    int hoverItem_ = -1;
    bool movingItem_ = false;
    bool resizingTextItem_ = false;
    bool itemDragUndoPushed_ = false;
    POINT itemDragLast_{};
    float resizeStartFontSize_ = 26.0f;
    float resizeStartBaseH_ = 30.0f;
    std::vector<PresItem> items_;
    std::vector<std::vector<PresItem>> undoStack_;
    std::vector<std::vector<PresItem>> redoStack_;
    std::vector<LaserPoint> laserTrail_;
    std::vector<Ripple> ripples_;

    std::wstring keyOsdText_;
    ULONGLONG keyOsdUntil_ = 0;
    bool dirty_ = true;
};

} // namespace yg
