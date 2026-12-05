#pragma once
#include "common.h"

namespace yg {

enum class ToolType {
    None = 0,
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
};

// 马赛克/模糊画笔涂抹模式的统一笔刷直径（逻辑像素，随滑块 1..20 平滑变化）
inline float maskBrushDiameter(float strokeWidth) {
    return std::clamp(strokeWidth * 3.8f + 12.0f, 16.0f, 96.0f);
}

struct Annotation {
    ToolType type = ToolType::Rect;
    uint32_t colorRgb = 0xEF4444;
    float strokeWidth = 3.0f;
    float zoom = 2.0f; // 放大镜专用倍率（1.5x ~ 4.0x）
    D2D1_POINT_2F start{ 0.0f, 0.0f };
    D2D1_POINT_2F end{ 0.0f, 0.0f };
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

    // 将选区底图与全部矢量图元合成为最终 32bpp BGRA 图像
    ImageBuffer compose(const ImageBuffer& fullImg, const RECT& selRect) const;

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

} // namespace yg
