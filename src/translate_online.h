#pragma once
#include "translate_engine.h"
#include "settings.h"

namespace yg {

// 在线翻译预设类型（与 AppSettings::translateProvider 一一对应）
enum TranslateProvider : int {
    TranslateOffline  = 0, // 本地离线 Bergamot（默认）
    TranslateBilibili = 1, // B站在线翻译（Index-Translate，免费免 Key，OpenAI 兼容）
    TranslateDoubao   = 2, // 豆包在线翻译（火山方舟，OpenAI 兼容）
    TranslateCustom   = 3, // 自定义 OpenAI 兼容接口
};

// 获取预设的默认 Base URL、模型名称与默认翻译系统提示词
std::wstring defaultTranslateBaseUrl(int provider);
std::wstring defaultTranslateModel(int provider);
std::wstring defaultTranslatePrompt();

// 触发翻译前统一前置校验：
// - 离线模式（TranslateOffline）：校验本地 translate 离线包是否就绪；
// - 在线模式（B站/豆包/自定义）：不检查本地 translate 文件夹，仅校验 Base URL / Model / 豆包 API Key 等配置。
bool validateTranslateReady(const AppSettings& settings, std::wstring& outErr);

// 通过 Windows 原生 WinHTTP 调用 OpenAI 兼容 Chat Completions 接口执行批量翻译
// 严格保持返回行数与 inputLines 等长，避免 OCR 译文覆盖错位
TranslateBatchResult translateOnlineBatch(const AppSettings& settings,
                                          const std::vector<std::wstring>& inputLines,
                                          const std::wstring& reqSrc = L"auto",
                                          const std::wstring& reqTgt = L"auto");

} // namespace yg
