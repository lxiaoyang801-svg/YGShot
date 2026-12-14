#pragma once
#include "common.h"
#include "annotation.h"
#include "settings.h"

#include <array>

namespace yg {

// 全屏实时演示画布：
// 支持穿透(默认Tab，可自定义)、激光笔、形状组(矩形/椭圆/直线/箭头)、画笔组(画笔/荧光笔)、遮挡组(马赛克/高斯模糊/智能橡皮擦)、
// 放大镜、序号步骤(①)、多行文字(T)、聚光灯(Esc返回)、透明/白板/黑板、点击波纹、按键OSD与Undo/Redo
class PresenterSession {
public:
    PresenterSession();
    ~PresenterSession();

    bool start(HINSTANCE hInst, HotkeySpec passHotkey = defaultCanvasPassHotkey(),
               std::function<void()> onClosed = nullptr);
    void setPassHotkey(HotkeySpec passHotkey);
    void setPassHotkeySuspended(bool suspend);
    void stop();
    bool isActive() const { return active_; }

private:
    enum class Tool {
        None,
        Rect,
        Ellipse,
        Triangle,
        Line,
        Arrow,
        Distance,
        Angle,
        Pen,
        Highlighter,
        Mosaic,
        Blur,
        SmartErase,
        Magnifier,
        Step,
        Text,
        Watermark,
        Spotlight,
    };

    enum class BoardMode { Transparent, White, Black };

    struct PresItem {
        Tool tool = Tool::Pen;
        uint32_t colorRgb = 0xEF4444;
        float width = 4.0f;
        float maskStrength = 4.0f; // 遮挡强度（马赛克块/模糊半径），与笔刷直径解耦；滚轮/滑块只改它
        float zoom = 2.0f; // 放大镜专用倍率 (1.5x ~ 8.0x)
        bool magnifierRect = false; // 放大镜形态：false=圆形, true=方形框选
        DistanceUnit distUnit = DistanceUnit::Mm;
        int distDecimals = 2;
        bool distHasCustom = false;
        double distCustomValue = 0.0;
        AngleRange angleRange = AngleRange::Deg180;
        AngleUnit angleUnit = AngleUnit::Degree;
        int angleDecimals = 0;
        float angleArcR = 0.0f; // 角度圆弧半径（0=自适应；拖弧中点后固定）
        D2D1_POINT_2F start{};
        D2D1_POINT_2F end{};
        D2D1_POINT_2F angleEnd{};
        // 箭头：中间控制点 / 路径形态 / 杆是否尾部收尖（与 Annotation 同款）
        D2D1_POINT_2F arrowMid{};
        ArrowKind arrowKind = ArrowKind::Straight;
        bool arrowTapered = false;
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
        float textAngle = 0.0f;      // 文字 / 矩形 / 椭圆共用旋转角度（度，绕各自局部矩形中心）
        // 方形四角独立圆角半径（TL,TR,BR,BL；0=直角，单位与坐标一致）：与截图侧 Annotation 同款
        std::array<float, 4> cornerRadii{};
        // 水印专用参数
        float watermarkAngle = -30.0f;
        float watermarkOpacity = 0.25f;
        // 马赛克/高斯模糊/智能橡皮擦局部处理后像素块（COW 共享，撤销栈零像素拷贝）及原点/缩放比
        std::shared_ptr<const ImageBuffer> maskImg;
        D2D1_POINT_2F maskOrigin{ 0.0f, 0.0f };
        float maskScaleX = 1.0f;
        float maskScaleY = 1.0f;
    };

    struct LaserPoint {
        D2D1_POINT_2F pt{};
        ULONGLONG tickMs = 0;
    };

    struct LaserStroke {
        uint32_t colorRgb = 0xEF4444;
        float width = 6.0f;
        std::vector<LaserPoint> pts;
    };

    struct Ripple {
        D2D1_POINT_2F pt{};
        uint32_t colorRgb = 0x38BDF8;
        ULONGLONG startMs = 0;
    };

    enum MainBtnId {
        MbPass = 0,
        MbGroupShape,
        MbGroupBrush,
        MbGroupMask,
        MbMagnifier,
        MbStep,
        MbText,
        MbWatermark,
        MbSpotlight,
        MbBoard,
        MbLaser,
        MbRipple,
        MbKeyOsd,
        MbUndo,
        MbRedo,
        MbClear,
        MbExit,
        MbCount
    };

    enum class SubBtnId {
        ToolRect, ToolEllipse, ToolTriangle, ToolLine, ToolArrow, ToolDistance, ToolAngle,
        ToolPen, ToolHighlighter,
        ToolMosaic, ToolBlur, ToolSmartErase, MaskBrush, MaskRect,
        MagCircle, MagRect,
        TextFont, TextBold, TextItalic, TextOutline,
        WatermarkText, WatermarkClear,
        Color0, Color1, Color2, Color3, Color4, Color5, Color6, CustomColor,
        OutlineColor0, OutlineColor1, OutlineColor2, OutlineColor3,
        OutlineColor4, OutlineColor5, OutlineColor6, OutlineCustomColor,
        DistCustom, DistUnitMm, DistUnitCm, DistUnitM, DistUnitKm, DistUnitMore, DistDecimals,
        Angle360, Angle180, AngleDeg, AngleRad, AngleDecimals,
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
    void discardUiRt();
    ID2D1RenderTarget* activeCanvasRt() const;
    void setCanvasHiddenForCapture(bool hidden);
    void applyClickThroughStyle();
    void registerSessionHotkeys(bool enable);
    void registerPassHotkey(bool enable);
    void renderCanvas();
    void drawBar(HDC dc);
    void layoutSubBar();
    void drawSubBar(HDC dc);
    void layoutOutlineBar();
    void drawOutlineBar(HDC dc);
    void repositionAttachedBars();
    bool showingLaserProps() const;
    bool shouldShowSubBar() const;
    bool isPointOnBars(POINT screenPt) const;
    void applySubSliderFromX(int x);
    void applyOutlineSliderFromX(int x);
    void applyWmAngleFromX(int x);
    void applyWmOpacityFromX(int x);
    int findWatermarkItem() const;
    int ensureWatermarkItem(bool pushUndoFirst);
    void syncWatermarkToItems(bool pushUndoFirst);
    void beginWmTextEdit();
    void commitWmTextEdit(bool apply);
    bool deleteWmSelection();
    void insertWmEditText(const std::wstring& s);
    bool handleWmEditKey(WPARAM wp, bool ctrl, bool shift);
    bool handleWmEditChar(wchar_t ch);
    void updateWmImePos();
    bool pickCustomColor(uint32_t initialRgb, uint32_t& outRgb);
    bool pickFontFamily(const std::wstring& currentFamily, POINT screenPt, std::wstring& outFamily,
                        const RECT* excludeScreenRect = nullptr);
    void buildMaskPatch(PresItem& item);
    void ensureDesktopSnap(bool needGpuBitmap = false);
    void releaseDesktopSnap();
    bool hasMagnifierItem() const;
    int nextStepNumber() const;
    D2D1_SIZE_F textSizeOf(const PresItem& it) const;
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
    // 编辑态旋转：局部矩形中心 / 世界→局部 / 局部→世界（与已提交文字共用 annotation.h 通用几何）
    D2D1_RECT_F activeTextLocalRect() const;
    D2D1_POINT_2F activeTextLocalPoint(D2D1_POINT_2F worldPt) const;
    D2D1_POINT_2F activeTextWorldPoint(D2D1_POINT_2F localPt) const;

    void beginDistEdit(int itemIdx, bool inBar);
    void commitDistEdit(bool apply);
    bool deleteDistSelection();
    bool handleDistEditKey(WPARAM wp, bool ctrl, bool shift);
    bool handleDistEditChar(wchar_t ch);

    RECT mainButtonRect(int idx) const;
    int hitMainButton(POINT pt) const;
    int hitSubButton(POINT pt) const;
    int hitOutlineButton(POINT pt) const;
    void onMainButtonClick(int idx);
    void onSubButtonClick(SubBtnId id);
    void onAnimTick();
    void pushLaserPoint(POINT screenPt);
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
    bool barDragCandidate_ = false;
    bool draggingBar_ = false;
    POINT barDragPressScr_{};
    POINT barDragOrigPos_{};
    bool subBarsBelow_ = false;
    bool thirdBarIsDist_ = false;
    bool thirdBarIsAngle_ = false;
    bool thirdBarIsWm_ = false;
    int hoverSub_ = -1;
    int downSub_ = -1;
    int hoverOutline_ = -1;
    int downOutline_ = -1;
    bool hoverSlider_ = false;
    bool draggingSlider_ = false;
    bool hoverOutlineSlider_ = false;
    bool draggingOutlineSlider_ = false;
    bool hoverWmAngle_ = false;
    bool draggingWmAngle_ = false;
    bool hoverWmOpacity_ = false;
    bool draggingWmOpacity_ = false;
    bool sliderUndoPushed_ = false;
    std::vector<SubBtn> subBtns_;
    std::vector<SubBtn> outlineBtns_;
    RECT subSliderTrack_{};
    RECT subSliderHit_{};
    RECT outlineSliderTrack_{};
    RECT outlineSliderHit_{};
    RECT wmAngleTrack_{};
    RECT wmAngleHit_{};
    RECT wmOpacityTrack_{};
    RECT wmOpacityHit_{};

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

    // 三条悬浮工具条各自复用"内存 DC + 兼容位图"，避免每次重绘都新建/销毁 GDI 对象
    struct BarSurface {
        HDC dc = nullptr;
        HBITMAP bmp = nullptr;
        HGDIOBJ oldBmp = nullptr;
        int w = 0;
        int h = 0;
    };
    BarSurface barSurf_;
    BarSurface subBarSurf_;
    BarSurface outlineSurf_;
    HDC acquireBarSurface(BarSurface& surface, HDC refDc, int w, int h);

    // 按颜色复用的纯色画刷（工具条绘制用）。画刷绑在渲染目标上，目标变化时自动作废。
    struct BrushEntry {
        D2D1_COLOR_F color{};
        ComPtr<ID2D1SolidColorBrush> brush;
    };
    ID2D1RenderTarget* barBrushOwner_ = nullptr;
    std::vector<BrushEntry> barBrushCache_;
    ComPtr<ID2D1SolidColorBrush> barBrushFor(const D2D1_COLOR_F& color);

    // 按参数复用的文字格式（与设备无关，无需随渲染目标重建而清空）
    struct TextFormatEntry {
        std::wstring family;
        std::wstring locale;
        float size = 0.0f;
        DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
        DWRITE_FONT_STYLE style = DWRITE_FONT_STYLE_NORMAL;
        DWRITE_TEXT_ALIGNMENT alignH = DWRITE_TEXT_ALIGNMENT_LEADING;
        DWRITE_PARAGRAPH_ALIGNMENT alignV = DWRITE_PARAGRAPH_ALIGNMENT_NEAR;
        ComPtr<IDWriteTextFormat> format;
    };
    std::vector<TextFormatEntry> textFormatCache_;
    ComPtr<IDWriteTextFormat> textFormatFor(const wchar_t* family, DWRITE_FONT_WEIGHT weight,
                                            DWRITE_FONT_STYLE style, float size, const wchar_t* locale,
                                            DWRITE_TEXT_ALIGNMENT alignH, DWRITE_PARAGRAPH_ALIGNMENT alignV);

    ImageBuffer desktopSnap_;
    ComPtr<ID2D1Bitmap> desktopSnapBmp_;
    ComPtr<ID2D1BitmapBrush> desktopSnapBrush_;
    bool desktopSnapDirty_ = true;
    ULONGLONG lastDragRenderMs_ = 0;

    HHOOK mouseHook_ = nullptr;
    HHOOK keyHook_ = nullptr;

    Tool tool_ = Tool::None;
    Tool prevTool_ = Tool::None;
    Tool lastShapeTool_ = Tool::Arrow;
    Tool lastBrushTool_ = Tool::Pen;
    Tool lastMaskTool_  = Tool::Mosaic;
    bool maskBrushMode_ = true; // 马赛克/模糊默认使用画笔自由涂抹，可切回矩形框选
    bool magnifierRectMode_ = false; // 放大镜形态：false=圆形, true=方形框选
    BoardMode board_ = BoardMode::Transparent;
    bool clickThrough_ = false;
    bool showLaser_ = false;
    bool laserPropActive_ = false;
    bool inModalDialog_ = false;
    bool showRipple_ = true;
    bool showKeyOsd_ = true;
    bool laserRenderPending_ = false;
    HotkeySpec passHotkey_ = defaultCanvasPassHotkey();
    bool passHotkeySuspended_ = false;
    bool passHookActive_ = false;
    HotkeyHookMatcher passMatcher_;

    // 每个标注工具各自记住自己的颜色默认值（索引 = Tool 枚举序号，None..Spotlight 共 18 项，
    // 前 17 项与截图侧 ToolType 同序）。替换原先所有工具共用的 activeColor_。
    std::array<uint32_t, 18> toolColor_ = [] {
        std::array<uint32_t, 18> a{};
        a.fill(0xEF4444);
        return a;
    }();
    uint32_t& colorFor(Tool t) { return toolColor_[static_cast<int>(t)]; }
    uint32_t laserColor_ = 0xEF4444;
    float laserWidth_ = 6.5f;     // 2..16
    // 每个标注工具各自记住自己的粗细默认值（索引 = Tool 枚举序号，None..Spotlight 共 18 项，
    // 前 17 项与截图侧 ToolType 同序）。替换原先所有工具共用的 activeStrokeW_。
    std::array<float, 18> toolStrokeW_ = [] {
        std::array<float, 18> a{};
        a.fill(4.0f);
        return a;
    }();
    float& strokeWFor(Tool t) { return toolStrokeW_[static_cast<int>(t)]; }
    float activeZoom_ = 2.0f;     // 1.5..8.0
    DistanceUnit activeDistUnit_ = DistanceUnit::Mm;
    int activeDistDecimals_ = 2;
    bool activeDistHasCustom_ = false;
    double activeDistCustomVal_ = 0.0;
    AngleRange activeAngleRange_ = AngleRange::Deg180;
    AngleUnit activeAngleUnit_ = AngleUnit::Degree;
    int activeAngleDecimals_ = 0;
    bool angleWaitingSecondArm_ = false;
    int angleDragHandle_ = -1;
    int distDragHandle_ = -1;    // 测量端点拖拽：0=start 1=end；-1=无
    int cornerDragIdx_ = -1;            // 方形：正在拖的圆角柄（0..3 = TL,TR,BR,BL）；-1=无
    bool cornerDragShift_ = false;      // 拖动中实时 Shift：true=四角统一为被拖角弧度
    std::array<float, 4> cornerDragStartR_{}; // 按下时四角半径快照（相对增量基准）
    float cornerDragStartProj_ = 0.0f;  // 按下时鼠标在该角对角线上的投影
    int triAnchorIdx_ = -1;      // 三角形：正在拖的顶点索引（0..n-1）；-1=无
    int triSegIdx_ = -1;         // 三角形：正在拖的中点柄所在段（0..n-1，含闭合段）；-1=拖顶点
    bool triSegPendingAdd_ = false; // 中点柄首次移动才插入新顶点
    float spotlightRadius_ = 150.0f; // 70..380 (逻辑值 * dpi_)
    float activeFontSize_ = 26.0f; // 12..120
    std::wstring activeFontFamily_ = L"Microsoft YaHei UI";
    bool activeBold_ = true;
    bool activeItalic_ = false;
    bool activeOutline_ = false;
    uint32_t activeOutlineColor_ = 0xFFFFFF;
    float activeOutlineWidth_ = 3.0f;
    // 水印活跃参数（默认参考 SnowAir：斜向平铺低透明度水印）
    std::wstring activeWmText_ = L"YGShot";
    uint32_t activeWmColor_ = 0x64748B;
    std::wstring activeWmFontFamily_ = L"Microsoft YaHei UI";
    float activeWmFontSize_ = 26.0f;
    float activeWmAngle_ = -30.0f;
    float activeWmOpacity_ = 0.25f;
    // 水印文字原位内联编辑状态
    bool wmEditing_ = false;
    std::wstring wmEditBuf_;
    std::wstring wmImeComp_;
    size_t wmEditCaret_ = 0;
    size_t wmEditAnchor_ = 0;
    ULONGLONG wmBlinkBase_ = 0;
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

    // 距离数值原位直改状态（双击画面原位直改 / 单击工具条数值格直改，与文字编辑同套选区与光标手感）
    bool distEditing_ = false;
    bool distEditInBar_ = false;
    int distEditIdx_ = -1;
    std::wstring distEditBuf_;
    size_t distEditCaret_ = 0;
    size_t distEditAnchor_ = 0;
    bool distEditSelecting_ = false;
    ULONGLONG distBlinkBase_ = 0;

    bool drawing_ = false;
    PresItem draftItem_;
    bool shiftLineActive_ = false;
    size_t shiftAnchorIdx_ = 0;
    int selectedItem_ = -1;
    int hoverItem_ = -1;
    bool pendingSelect_ = false;
    int pendingSelectIdx_ = -1;
    POINT pendingPressPt_{};
    bool movingItem_ = false;
    bool resizingTextItem_ = false;
    bool rotatingTextItem_ = false;
    bool resizingItem_ = false;  // 右下角圆点整体等比缩放（序号/放大镜/遮挡/画笔）
    // 固定中心 + 初始距离 + 按下时快照：每帧从快照重算，不累积误差
    D2D1_POINT_2F resizeItemCenter_{};
    float resizeItemBaseDist_ = 1.0f;
    PresItem resizeItemSnapshot_;
    int dragArrowHandle_ = -1;   // 箭头控制点拖拽：0=头 1=尾 2=中；-1=无
    int lineAnchorIdx_ = -1;     // 直线：正在拖的锚点索引（0=start, 1..n=中间锚点, n+1=end）
    int lineSegIdx_ = -1;        // 直线：正在拖的中点柄所在段索引（0..n）；-1=拖锚点
    bool lineSegPendingAdd_ = false; // 中点柄首次移动才插入新锚点，避免按下未动就多点
    float rotateLastPointer_ = 0.0f;
    float textEditAngle_ = 0.0f;
    bool itemDragUndoPushed_ = false;
    POINT itemDragLast_{};
    float resizeStartFontSize_ = 26.0f;
    float resizeStartBaseH_ = 30.0f;
    std::vector<PresItem> items_;
    std::vector<std::vector<PresItem>> undoStack_;
    std::vector<std::vector<PresItem>> redoStack_;
    std::vector<LaserStroke> laserStrokes_;
    std::vector<Ripple> ripples_;

    std::wstring keyOsdText_;
    ULONGLONG keyOsdUntil_ = 0;
    ULONGLONG lastBlinkPhase_ = 0;
    ULONGLONG lastDistBlinkPhase_ = 0;
    ULONGLONG lastWmBlinkPhase_ = 0;
    ULONGLONG wheelUndoAtMs_ = 0;
    int wheelUndoItem_ = -2;
    bool dirty_ = true;
};

} // namespace yg
