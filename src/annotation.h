#pragma once
#include "common.h"
#include "selection_region.h"

namespace yg {

enum class ToolType {
    None = 0,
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
};

// 马赛克/模糊画笔涂抹模式的统一笔刷直径（逻辑像素，随滑块 1..20 平滑变化）
inline float maskBrushDiameter(float strokeWidth) {
    return std::clamp(strokeWidth * 3.8f + 12.0f, 16.0f, 96.0f);
}

enum class DistanceUnit {
    Mm = 0,
    Cm,
    M,
    Km,
    Px,
    Pt,
    In,
    Ft,
    Um,
};

enum class AngleRange {
    Deg180 = 0,
    Deg360,
};

enum class AngleUnit {
    Degree = 0,
    Radian,
};

struct Annotation {
    ToolType type = ToolType::Rect;
    uint32_t colorRgb = 0xEF4444;
    float strokeWidth = 3.0f;
    float zoom = 2.0f; // 放大镜专用倍率（1.5x ~ 4.0x）
    bool magnifierRect = false; // 放大镜形态：false=圆形, true=方形框选
    DistanceUnit distUnit = DistanceUnit::Mm;
    int distDecimals = 2; // 距离小数位数：0=整数, 1/2/3 位小数
    bool distHasCustom = false;
    double distCustomValue = 0.0;
    AngleRange angleRange = AngleRange::Deg180;
    AngleUnit angleUnit = AngleUnit::Degree;
    int angleDecimals = 0; // 角度小数位数：0=整数, 1/2/3 位小数
    D2D1_POINT_2F start{ 0.0f, 0.0f };
    D2D1_POINT_2F end{ 0.0f, 0.0f };
    D2D1_POINT_2F angleEnd{ 0.0f, 0.0f }; // 角度测量第二条边端点（start=顶点, end=边1端点, angleEnd=边2端点）
    std::vector<D2D1_POINT_2F> points;
    int stepNumber = 1;
    std::wstring text;
    std::wstring fontFamily = L"Microsoft YaHei UI";
    float fontSize = 22.0f;
    bool bold = true;
    bool italic = false;
    bool outline = false;
    uint32_t outlineColorRgb = 0xFFFFFF;
    float outlineWidth = 3.0f;
    float watermarkAngle = -30.0f;  // 水印旋转角度（-180°..+180°）
    float watermarkOpacity = 0.25f; // 水印透明度（0.05..1.0）
    ImageBuffer erasePatch;         // 智能橡皮擦预计算局部修复补丁（预乘 BGRA，零帧重算）
    RECT eraseRect{};               // erasePatch 对应原图坐标
};

class AnnotationDocument {
public:
    void clear();
    void pushUndoSnapshot();
    bool undo();
    bool redo();
    bool canUndo() const { return !undoStack_.empty(); }
    bool canRedo() const { return !redoStack_.empty(); }

    int add(Annotation item);
    void removeAt(int index);
    void moveAt(int index, float dx, float dy);

    int hitTest(D2D1_POINT_2F pt) const;
    D2D1_RECT_F boundsOf(const Annotation& a) const;
    int nextStepNumber() const;

    const std::vector<Annotation>& items() const { return items_; }
    std::vector<Annotation>& itemsMut() { return items_; }

    // 为 SmartErase 图元按当前底图生成内容识别填充补丁（自动叠加已有 SmartErase 层，支持连续抹除）
    void bakeSmartErase(Annotation& item, const ImageBuffer& baseImg) const;

    // 统一渲染单个图元（屏幕覆盖层 originOffset={0,0}，离屏导出 originOffset={-sel.left,-sel.top}）
    static void drawItem(ID2D1RenderTarget* rt, const ImageBuffer& fullImg,
                         const Annotation& a, bool selected, D2D1_POINT_2F originOffset);

    // 统一文字布局与渲染（供图元显示、离屏合成与无框直绘编辑器共用，确保字体/粗体/斜体/描边完全一致）
    static ComPtr<IDWriteTextLayout> createTextLayout(const std::wstring& text, float fontSize,
                                                      bool bold, bool italic,
                                                      const std::wstring& fontFamily = L"Microsoft YaHei UI");
    static void drawStyledText(ID2D1RenderTarget* rt, IDWriteTextLayout* layout,
                               D2D1_POINT_2F pos, uint32_t colorRgb, bool outline,
                               uint32_t outlineColorRgb, float outlineWidth);
    static void drawTriangleShape(ID2D1RenderTarget* rt, D2D1_RECT_F normRc,
                                  uint32_t colorRgb, float strokeWidth);
    struct DistanceInlineEditDraw {
        const std::wstring* editBuf = nullptr; // 非空表示原位编辑中，绘制 *editBuf + " " + unit
        size_t anchorPos = 0;                  // 选区起点索引（与 caretPos 构成选区范围）
        size_t caretPos = 0;                   // 光标在 editBuf 中的字符索引
        bool showFrame = true;                 // 是否绘制文字同款蓝色虚线编辑框
        bool caretVisible = true;              // 光标闪烁状态
    };
    static void drawDistanceMeasure(ID2D1RenderTarget* rt, D2D1_POINT_2F p0, D2D1_POINT_2F p1,
                                    uint32_t colorRgb, float strokeWidth,
                                    DistanceUnit unit = DistanceUnit::Mm, int decimals = 2,
                                    bool hasCustom = false, double customValue = 0.0,
                                    float dpiScale = 1.0f,
                                    const DistanceInlineEditDraw* inlineEdit = nullptr);
    static D2D1_RECT_F distanceLabelRect(D2D1_POINT_2F p0, D2D1_POINT_2F p1, float strokeWidth,
                                         const std::wstring& labelText, float dpiScale = 1.0f);
    static size_t hitTestDistanceInlineCaret(D2D1_POINT_2F p0, D2D1_POINT_2F p1, float strokeWidth,
                                             DistanceUnit unit, const std::wstring& editBuf,
                                             D2D1_POINT_2F clickPt, float dpiScale = 1.0f);
    static void drawAngleMeasure(ID2D1RenderTarget* rt, D2D1_POINT_2F vertex,
                                 D2D1_POINT_2F arm1, D2D1_POINT_2F arm2,
                                 bool hasSecondArm, uint32_t colorRgb, float strokeWidth,
                                 AngleRange rangeMode = AngleRange::Deg180,
                                 AngleUnit unit = AngleUnit::Degree,
                                 int decimals = 0, float dpiScale = 1.0f);
    static void drawWatermarkTiled(ID2D1RenderTarget* rt, D2D1_RECT_F targetRect,
                                   const std::wstring& text, const std::wstring& fontFamily,
                                   float fontSize, uint32_t colorRgb,
                                   float angleDeg, float opacity, float dpiScale = 1.0f);

    // 将选区底图与全部矢量图元合成为最终 32bpp BGRA 图像
    ImageBuffer compose(const ImageBuffer& fullImg, const RECT& selRect) const;
    // 多选区合并合成：外接包围盒为画布，并集选区内保留原图与标注（含满铺水印），空白处全透明 (Alpha=0)
    ImageBuffer compose(const ImageBuffer& fullImg, const SelectionRegion& region) const;
    // 在已合并好的透明/异形底图上叠加新绘制的标注与满铺水印（严格保留原底图 Alpha 掩码，空白处绝对透明）
    ImageBuffer composeOnMerged(const ImageBuffer& mergedBase, const RECT& mergedScreenRect,
                                const SelectionRegion& localCompactRegion) const;

private:
    std::vector<Annotation> items_;
    std::vector<std::vector<Annotation>> undoStack_;
    std::vector<std::vector<Annotation>> redoStack_;
};

// 将 DirectWrite 字体家族名转为工具栏简短中文/可读标签
std::wstring friendlyFontLabel(const std::wstring& family);

// 弹出原生字体选择菜单（常用已安装字体 + “更多系统字体...”系统字体框），返回是否选中新字体
bool pickFontFamilyMenu(HWND owner, POINT screenPt, const std::wstring& currentFamily,
                        std::wstring& outFamily, const RECT* excludeScreenRect = nullptr);

// 距离工具：单位文案、数值格式化、输入解析、更多单位与小数位弹出菜单
const wchar_t* distanceUnitLabel(DistanceUnit unit);
std::wstring formatDistanceNumber(float lenPx, DistanceUnit unit, int decimals, bool hasCustom, double customValue);
std::wstring formatDistanceLabel(float lenPx, DistanceUnit unit, int decimals, bool hasCustom, double customValue);
std::wstring formatDistanceShortNumber(double val);
bool parseDistanceCustomInput(const std::wstring& input, bool& outHasCustom, double& outValue);
bool pickDistanceMoreUnitMenu(HWND owner, POINT screenPt, DistanceUnit currentUnit,
                              DistanceUnit& outUnit, const RECT* excludeScreenRect = nullptr);
bool pickDistanceDecimalsMenu(HWND owner, POINT screenPt, int currentDecimals,
                              int& outDecimals, const RECT* excludeScreenRect = nullptr);

// 角度测量：根据顶点与两射线端点计算弧度并格式化度数/弧度文案
double computeAngleMeasureRadians(D2D1_POINT_2F vertex, D2D1_POINT_2F arm1, D2D1_POINT_2F arm2, AngleRange rangeMode);
std::wstring formatAngleLabel(double radians, AngleUnit unit, int decimals);

} // namespace yg
