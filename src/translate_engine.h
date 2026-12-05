#pragma once
#include "common.h"

namespace yg {

struct TranslateBatchResult {
    bool ok = false;
    std::wstring error;
    std::wstring direction; // 例如 L"en-zh" 或 L"zh-en"
    std::vector<std::wstring> lines;
    double elapsedMs = 0.0;
};

// 语种脚本检测：返回 L"zh" / L"en" / L""（参考 CM-idea/SnowAir TranslateLangs.h, Apache-2.0）
std::wstring detectTextLang(const std::wstring& text);

// 解析翻译方向（返回 L"en-zh" 或 L"zh-en"）
std::wstring resolveTranslatePair(const std::wstring& joinedText,
                                  const std::wstring& reqSrc = L"auto",
                                  const std::wstring& reqTgt = L"auto");

// 本地离线 Bergamot 翻译引擎封装（动态加载 bergamot.dll，按语言对缓存句柄）
class TranslateEngine {
public:
    TranslateEngine() = default;
    ~TranslateEngine() { unload(); }

    TranslateEngine(const TranslateEngine&) = delete;
    TranslateEngine& operator=(const TranslateEngine&) = delete;

    // 批量翻译多行文本（进程内复用当前方向模型，换向才重载）
    TranslateBatchResult translateBatch(const std::wstring& packDir,
                                        const std::vector<std::wstring>& inputLines,
                                        const std::wstring& reqSrc = L"auto",
                                        const std::wstring& reqTgt = L"auto");

    void unload();

private:
    using BergInitFn      = void* (__cdecl*)(const char** configPaths, int numPaths);
    using BergTranslateFn = char* (__cdecl*)(void* translator, const char* text, bool html);
    using BergFreeFn      = void  (__cdecl*)(void* translator);

    bool ensurePairLoaded(const std::wstring& packDir, const std::wstring& pairId, std::wstring& outErr);

    HMODULE mod_ = nullptr;
    BergInitFn initFn_ = nullptr;
    BergTranslateFn translateFn_ = nullptr;
    BergFreeFn freeFn_ = nullptr;
    void* handle_ = nullptr;
    std::wstring loadedDir_;
    std::wstring loadedPair_;
};

} // namespace yg
