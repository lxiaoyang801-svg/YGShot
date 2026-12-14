#pragma once
#include "common.h"
#include "capture.h"
#include "ocr_engine.h"

namespace yg {

// 仿 Snow Shot 原图沉浸式 OCR / 翻译覆盖层：
// - OKLab 感知色彩主背景采样（纯色填充 / 柔和模糊双模式）与原文真实字色还原
// - DirectWrite 墨迹边界自适应字号与段落折行（不溢出、不重叠）
// - 原图直接拖选局部文字、双击选段、Ctrl+A 全选、Ctrl+C 复制文本（不烧录进导出图片）
class OcrOverlayLayer {
public:
    enum class Action {
        None,
        CopiedText,    // 已复制选中文本或全文到剪贴板
        SwitchToPanel, // 用户点击「侧边栏」按钮请求切到经典侧边面板
        Closed,        // 用户点击关闭按钮
    };

    struct Block {
        int paragraphId = 0;
        RECT bounds{};                 // 轴对齐外包矩形（图像局部坐标）
        bool rotated = false;          // 倾斜文本块（|angleRad| > ~2°）
        float cx = 0.0f;               // 旋转框中心（图像局部坐标）
        float cy = 0.0f;
        float rw = 0.0f;               // 旋转框宽度（沿文本方向）
        float rh = 0.0f;               // 旋转框高度（沿行高法向）
        float angleRad = 0.0f;         // 文本方向相对水平 +X 夹角（弧度）
        std::vector<RECT> lineRects;   // 原始各行图像局部坐标
        float medianLineH = 18.0f;
        std::wstring sourceText;
        std::wstring translatedText;
        uint32_t bgRgb = 0xFFFFFF;
        uint32_t fgRgb = 0x0F172A;
        ImageBuffer blurImg;           // 柔和模糊模式的局部缓存图
        RECT blurRect{};               // blurImg 对应图像坐标
        ComPtr<IDWriteTextLayout> cachedLayout;
        std::wstring cachedText;
        float cachedW = 0.0f;
        float cachedH = 0.0f;
        float cachedFontSize = 14.0f;
        float textScaleX = 1.0f;
        float textScaleY = 1.0f;
        bool layoutOverflow = false;
    };

    OcrOverlayLayer() = default;

    // 静态工具：按 OcrResult::lines 的 paragraphId 聚合并提取待翻译段落列表（与 loadResult 100% 对齐）
    static std::vector<std::wstring> buildParagraphTexts(const OcrResult& ocr);

    // 载入 OCR 结果（可选附带按 buildParagraphTexts 顺序一一对应的翻译结果）
    void loadResult(const ImageBuffer& cropImg, const OcrResult& ocr,
                    const std::vector<std::wstring>* translatedParagraphs = nullptr,
                    bool isTranslateMode = false);

    void clear();
    bool active() const { return active_; }
    bool isTranslateMode() const { return isTranslateMode_; }
    bool showingTranslation() const { return isTranslateMode_ && showTranslation_; }
    bool hasSelection() const;

    // 评估当前翻译结果是否适合干净覆盖在原图上（若严重溢出/重叠/大倾角膨胀/竖排为主，返回 false 由宿主自动回退侧边栏）
    bool isTranslationOverlayClean(float scaleX, float scaleY) const;

    // 渲染覆盖层与右上角轻巧悬浮胶囊（targetRect 为当前 RT 中图像绘制的目标矩形）
    void render(ID2D1RenderTarget* rt, const D2D1_RECT_F& targetRect, float dpi);

    // 交互事件（pt 为宿主窗口客户区坐标，targetRect 为图像绘制目标矩形）
    bool hitTestPoint(POINT pt, const D2D1_RECT_F& targetRect) const;
    bool isCursorIBeam(POINT pt, const D2D1_RECT_F& targetRect) const;
    bool isCursorHand(POINT pt, const D2D1_RECT_F& targetRect) const;

    bool onLButtonDown(POINT pt, const D2D1_RECT_F& targetRect, float dpi, Action& outAction);
    bool onMouseMove(POINT pt, const D2D1_RECT_F& targetRect, float dpi);
    bool onLButtonUp(POINT pt, const D2D1_RECT_F& targetRect, float dpi, HWND copyHwnd, Action& outAction);
    bool onLButtonDblClk(POINT pt, const D2D1_RECT_F& targetRect);
    bool onKeyDown(WPARAM wp, bool ctrl, HWND copyHwnd, Action& outAction);

    // 获取选中的文本（若无选中则返回当前视图全部文本）
    std::wstring selectedOrAllText() const;
    std::wstring allText() const;
    const OcrResult& lastOcrResult() const { return lastOcr_; }

private:
    enum class BarBtnId { CopyAll, ToggleTrans, ToggleFill, ToPanel, Close };
    struct BarBtn {
        BarBtnId id;
        D2D1_RECT_F rc{};
        std::wstring label;
    };

    void layoutBar(const D2D1_RECT_F& targetRect, float dpi);
    void ensureBlockLayout(Block& blk, float scaleX, float scaleY) const;
    const std::wstring& blockDisplayText(const Block& blk) const;
    void hitTestChar(POINT pt, const D2D1_RECT_F& targetRect, int& outBlock, size_t& outPos) const;
    void normalizeSel(int& b0, size_t& p0, int& b1, size_t& p1) const;
    int hitBarBtn(POINT pt) const;

    bool active_ = false;
    bool isTranslateMode_ = false;
    bool showTranslation_ = false;
    bool blurFill_ = false; // false=智能纯色填充(默认), true=柔和模糊
    int imgW_ = 0;
    int imgH_ = 0;
    OcrResult lastOcr_;
    std::vector<Block> blocks_;

    // 跨块文字选区
    bool selecting_ = false;
    int anchorBlock_ = -1;
    size_t anchorPos_ = 0;
    int caretBlock_ = -1;
    size_t caretPos_ = 0;
    int hoverBlock_ = -1;

    // 轻巧悬浮操作条
    D2D1_RECT_F barRect_{};
    std::vector<BarBtn> barBtns_;
    int hoverBarBtn_ = -1;
    int downBarBtn_ = -1;
    bool barCacheValid_ = false;
    D2D1_RECT_F barCacheTarget_{};
    float barCacheDpi_ = 0.0f;
    bool barCacheTransMode_ = false;
    bool barCacheShowTrans_ = false;
    bool barCacheBlurFill_ = false;
};

} // namespace yg
