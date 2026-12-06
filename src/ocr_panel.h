#pragma once
#include "ocr_engine.h"

namespace yg {

// 无标题栏轻量 OCR 结果侧边卡片（参考 MrTangLuyao/sniplite/src/ocr_ui.c）：
// - 高度自动跟随选区矩形高度，表格模式下按列总宽自动扩宽（不遮挡选区，左右自动避让）
// - 面板已打开时原地更新内容与尺寸，不闪烁且保留 Markdown / 双语偏好
void showOcrResultPanel(HINSTANCE hInst, HWND owner, const OcrResult& res, RECT anchorRectScreen,
                        bool autoCloseOnBlur = false, std::function<void()> onCopied = nullptr);

// 兼容单点锚点重载
void showOcrResultPanel(HINSTANCE hInst, HWND owner, const OcrResult& res, POINT anchorScreen,
                        bool autoCloseOnBlur = false, std::function<void()> onCopied = nullptr);

// 复用同一无标题栏自动关闭卡片样式展示离线翻译结果（支持「仅译文 / 双语对照 / 表格 / Markdown」一键切换）
void showTranslateResultPanel(HINSTANCE hInst, HWND owner,
                              const std::wstring& direction,
                              const std::wstring& translatedText,
                              const std::wstring& bilingualText,
                              size_t lineCount, double totalMs,
                              RECT anchorRectScreen,
                              bool autoCloseOnBlur = false,
                              std::function<void()> onCopied = nullptr,
                              const std::wstring& translatedTableText = L"");

void showTranslateResultPanel(HINSTANCE hInst, HWND owner,
                              const std::wstring& direction,
                              const std::wstring& translatedText,
                              const std::wstring& bilingualText,
                              size_t lineCount, double totalMs,
                              POINT anchorScreen,
                              bool autoCloseOnBlur = false,
                              std::function<void()> onCopied = nullptr,
                              const std::wstring& translatedTableText = L"");

// 从 OCR TSV 表格提取非空单元格文本列表，并将译文按原行列结构精确回填为译文 TSV 表格
std::vector<std::wstring> extractTsvNonEmptyCells(const std::wstring& tsv);
std::wstring rebuildTsvWithTranslatedCells(const std::wstring& srcTsv,
                                           const std::vector<std::wstring>& translatedCells);

// 在选区旁立即展开/原地跟随面板并显示加载状态（参考 sniplite panel_place）
void placeOcrPanelForRect(HINSTANCE hInst, HWND owner, RECT anchorRectScreen,
                          bool isTranslateMode, const wchar_t* statusHint,
                          std::function<void()> onCopied = nullptr);

// 选区拖拽/缩放过程中实时跟随调整面板位置与高度（liveDrag=true 时平移零重排、缩放自适应节流）
void repositionOcrResultPanel(RECT anchorRectScreen, bool liveDrag = false);

void closeOcrResultPanel();
bool isOcrResultPanelOpen();
bool isOcrResultPanelTranslateMode();

} // namespace yg
