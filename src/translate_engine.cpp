#include "translate_engine.h"
#include "overlay_pack.h"
#include <filesystem>

namespace yg {

namespace {

std::string wideToCodePage(const std::wstring& s, UINT cp) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(cp, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(cp, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWideStrict(const char* s, bool& outValid) {
    outValid = true;
    if (!s || !*s) return {};
    // 严格校验 UTF-8 合法性，防止 byte-fallback 残缺字节变成 U+FFFD () 乱码
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, nullptr, 0);
    if (n <= 1) {
        outValid = false;
        return {};
    }
    std::wstring out(static_cast<size_t>(n - 1), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, out.data(), n) <= 0) {
        outValid = false;
        return {};
    }
    if (out.find(L'\xFFFD') != std::wstring::npos) {
        outValid = false;
        return {};
    }
    return out;
}

struct ScriptCounts {
    int han = 0;
    int lat = 0;
};

ScriptCounts countHanAndLat(const std::wstring& s) {
    ScriptCounts sc;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF) { ++i; continue; }
        if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) || (c >= 0xF900 && c <= 0xFAFF)) {
            ++sc.han;
        } else if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) {
            ++sc.lat;
        }
    }
    return sc;
}

// 优先转 8.3 短路径避免中文目录在非 UTF-8 CRT 下打不开文件
std::wstring toShortPathIfPossible(const std::wstring& path) {
    DWORD needed = GetShortPathNameW(path.c_str(), nullptr, 0);
    if (needed > 1 && needed < 4096) {
        std::wstring buf(needed, L'\0');
        DWORD got = GetShortPathNameW(path.c_str(), buf.data(), needed);
        if (got > 0 && got < needed) {
            buf.resize(got);
            return buf;
        }
    }
    return path;
}

bool isWhitespaceOnly(const std::wstring& s) {
    for (wchar_t c : s) {
        if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n') return false;
    }
    return true;
}

bool hasLettersOrHan(const std::wstring& s) {
    for (wchar_t c : s) {
        if ((c >= 0x4E00 && c <= 0x9FFF) || (c >= 0x3400 && c <= 0x4DBF) ||
            (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z')) {
            return true;
        }
    }
    return false;
}

} // namespace

std::wstring detectTextLang(const std::wstring& text) {
    ScriptCounts sc = countHanAndLat(text);
    int total = sc.han + sc.lat;
    if (total <= 0) return {};
    // 汉字占比 >= 30% 即视为中文（中英混排文件名/技术术语里常夹英文扩展名，如 YG截图_OCR.exe）
    if (sc.han * 100 >= total * 30) return L"zh";
    return L"en";
}

std::wstring resolveTranslatePair(const std::wstring& joinedText,
                                  const std::wstring& reqSrc,
                                  const std::wstring& reqTgt) {
    auto norm = [](const std::wstring& v) -> std::wstring {
        if (_wcsicmp(v.c_str(), L"zh") == 0 || _wcsicmp(v.c_str(), L"zh-CN") == 0 || _wcsicmp(v.c_str(), L"zh-Hans") == 0)
            return L"zh";
        if (_wcsicmp(v.c_str(), L"en") == 0 || _wcsicmp(v.c_str(), L"en-US") == 0)
            return L"en";
        return L"auto";
    };

    std::wstring src = norm(reqSrc);
    std::wstring tgt = norm(reqTgt);

    if (src == L"auto") {
        std::wstring d = detectTextLang(joinedText);
        src = d.empty() ? L"en" : d;
    }
    if (tgt == L"auto" || tgt == src) {
        tgt = (src == L"zh") ? L"en" : L"zh";
    }
    return src + L"-" + tgt;
}

void TranslateEngine::unload() {
    if (freeFn_ && handle_) {
        freeFn_(handle_);
    }
    handle_ = nullptr;
    if (mod_) {
        FreeLibrary(mod_);
        mod_ = nullptr;
    }
    initFn_ = nullptr;
    translateFn_ = nullptr;
    freeFn_ = nullptr;
    loadedDir_.clear();
    loadedPair_.clear();
}

bool TranslateEngine::ensurePairLoaded(const std::wstring& packDir, const std::wstring& pairId, std::wstring& outErr) {
    if (handle_ && loadedDir_ == packDir && loadedPair_ == pairId) {
        return true;
    }

    // 换方向时释放旧模型句柄；仅目录变化或首次时加载 DLL
    if (freeFn_ && handle_) {
        freeFn_(handle_);
        handle_ = nullptr;
        loadedPair_.clear();
    }

    std::error_code ec;
    std::filesystem::path root(packDir);
    std::filesystem::path dllPath = root / L"bergamot.dll";
    if (!std::filesystem::is_regular_file(dllPath, ec)) {
        outErr = getTranslateMissingHint();
        return false;
    }

    std::filesystem::path cfgPath = root / L"models" / pairId / L"config.intgemm8bitalpha.yml";
    if (!std::filesystem::is_regular_file(cfgPath, ec)) {
        outErr = L"离线翻译模型缺少方向：" + pairId;
        return false;
    }

    if (!mod_ || loadedDir_ != packDir) {
        unload();
        // 先加入 OCR/VC 运行时查找目录（如同目录无 vcruntime，仍依赖系统）
        mod_ = LoadLibraryExW(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod_) {
            outErr = L"加载 bergamot.dll 失败（错误码 " + std::to_wstring(GetLastError()) + L"）";
            return false;
        }
        initFn_      = reinterpret_cast<BergInitFn>(GetProcAddress(mod_, "translator_initialize"));
        translateFn_ = reinterpret_cast<BergTranslateFn>(GetProcAddress(mod_, "translator_translate"));
        freeFn_      = reinterpret_cast<BergFreeFn>(GetProcAddress(mod_, "translator_free"));
        if (!initFn_ || !translateFn_ || !freeFn_) {
            unload();
            outErr = L"bergamot.dll 导出接口不匹配";
            return false;
        }
        loadedDir_ = packDir;
    }

    // 使用宽字符 SetCurrentDirectoryW 临时切入模型目录，再传纯 ASCII 文件名给 bergamot.dll：
    // 彻底规避任意中文/非 ASCII 路径下非 Unicode CRT 或缺少 8.3 短名导致 bergamot 异常终止的问题
    std::wstring prevDir;
    if (DWORD need = GetCurrentDirectoryW(0, nullptr); need > 0) {
        prevDir.resize(need);
        DWORD got = GetCurrentDirectoryW(need, prevDir.data());
        if (got > 0 && got < need) {
            prevDir.resize(got);
        } else {
            prevDir.clear();
        }
    }
    std::wstring modelDir = cfgPath.parent_path().wstring();
    bool chdirOk = (SetCurrentDirectoryW(modelDir.c_str()) != FALSE);
    if (chdirOk) {
        const char* relPaths[1] = { "config.intgemm8bitalpha.yml" };
        handle_ = initFn_(relPaths, 1);
        if (!prevDir.empty()) {
            SetCurrentDirectoryW(prevDir.c_str());
        }
    } else {
        std::wstring shortCfg = toShortPathIfPossible(cfgPath.wstring());
        std::string acpPath = wideToCodePage(shortCfg, CP_ACP);
        const char* cpaths[1] = { acpPath.c_str() };
        handle_ = initFn_(cpaths, 1);
    }
    if (!handle_) {
        outErr = L"离线翻译模型初始化失败（请检查 " + pairId + L" 模型文件是否完整）";
        return false;
    }

    loadedPair_ = pairId;
    return true;
}

TranslateBatchResult TranslateEngine::translateBatch(const std::wstring& packDir,
                                                     const std::vector<std::wstring>& inputLines,
                                                     const std::wstring& reqSrc,
                                                     const std::wstring& reqTgt) {
    TranslateBatchResult res;
    if (inputLines.empty()) {
        res.error = L"待翻译文本为空";
        return res;
    }

    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    std::wstring joined;
    for (const auto& ln : inputLines) {
        if (!ln.empty()) {
            if (!joined.empty()) joined += L" ";
            joined += ln;
        }
    }
    std::wstring pairId = resolveTranslatePair(joined, reqSrc, reqTgt);
    res.direction = pairId;

    std::wstring err;
    if (!ensurePairLoaded(packDir, pairId, err)) {
        res.error = err;
        return res;
    }

    res.lines.reserve(inputLines.size());
    const bool isEnToZh = (pairId == L"en-zh");
    const bool isZhToEn = (pairId == L"zh-en");
    for (const auto& ln : inputLines) {
        if (isWhitespaceOnly(ln) || !hasLettersOrHan(ln)) {
            // 纯数字/符号/空白行保留原文
            res.lines.push_back(ln);
            continue;
        }
        ScriptCounts sc = countHanAndLat(ln);
        // 关键防乱码保护：
        // 1) en-zh 模型的英文词表不认识汉字，把已含汉字的行送进 en-zh 会触发 byte-fallback 产生乱码()和胡译！
        //    因此 en-zh 模式下，凡是已含汉字且英文并非压倒性主体（或无连续英文词）的行，直接原样保留。
        // 2) zh-en 模式下，纯英文（0 个汉字）行本身已是目标语，直接原样保留。
        if (isEnToZh && (sc.han > 0 || sc.lat < 2)) {
            res.lines.push_back(ln);
            continue;
        }
        if (isZhToEn && sc.han == 0) {
            res.lines.push_back(ln);
            continue;
        }

        std::string u8 = wideToCodePage(ln, CP_UTF8);
        char* out = translateFn_(handle_, u8.c_str(), false);
        if (out) {
            bool validUtf8 = false;
            std::wstring translated = utf8ToWideStrict(out, validUtf8);
            CoTaskMemFree(out);
            res.lines.push_back((validUtf8 && !translated.empty()) ? std::move(translated) : ln);
        } else {
            res.lines.push_back(ln);
        }
    }

    QueryPerformanceCounter(&t1);
    res.elapsedMs = (freq.QuadPart > 0)
        ? (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart))
        : 0.0;
    res.ok = true;
    return res;
}

} // namespace yg
