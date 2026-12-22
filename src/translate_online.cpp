#include "translate_online.h"
#include "overlay_pack.h"
#include <winhttp.h>
#include <algorithm>
#include <chrono>
#include <cstring>

namespace yg {

namespace {

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::wstring trimW(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return s.substr(a, b - a);
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8]{};
                snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

void appendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// 从 JSON 文本中解析从引号开始的字符串字面量（pos 指向开引号 '"'），成功时 pos 推进到闭引号后
bool parseJsonStringAt(const std::string& json, size_t& pos, std::string& out) {
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    out.clear();
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '"') return true;
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (pos >= json.size()) return false;
        char esc = json[pos++];
        switch (esc) {
        case '"':  out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/':  out.push_back('/'); break;
        case 'b':  out.push_back('\b'); break;
        case 'f':  out.push_back('\f'); break;
        case 'n':  out.push_back('\n'); break;
        case 'r':  out.push_back('\r'); break;
        case 't':  out.push_back('\t'); break;
        case 'u': {
            if (pos + 4 > json.size()) return false;
            int h0 = hexVal(json[pos]), h1 = hexVal(json[pos + 1]),
                h2 = hexVal(json[pos + 2]), h3 = hexVal(json[pos + 3]);
            if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return false;
            uint32_t cp = static_cast<uint32_t>((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
            pos += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= json.size() &&
                json[pos] == '\\' && json[pos + 1] == 'u') {
                int l0 = hexVal(json[pos + 2]), l1 = hexVal(json[pos + 3]),
                    l2 = hexVal(json[pos + 4]), l3 = hexVal(json[pos + 5]);
                if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                    uint32_t low = static_cast<uint32_t>((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                    if (low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                        pos += 6;
                    }
                }
            }
            appendUtf8Codepoint(out, cp);
            break;
        }
        default:
            out.push_back(esc);
            break;
        }
    }
    return false;
}

// 在 JSON 中从 startPos 起查找 `"key"` : "value" 字符串字段
bool extractJsonStringField(const std::string& json, const char* key, size_t startPos, std::string& outVal) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t pos = startPos;
    while (pos < json.size()) {
        size_t found = json.find(needle, pos);
        if (found == std::string::npos) return false;
        size_t p = found + needle.size();
        while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
        if (p < json.size() && json[p] == ':') {
            ++p;
            while (p < json.size() && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
            if (p < json.size() && json[p] == '"') {
                return parseJsonStringAt(json, p, outVal);
            }
        }
        pos = found + needle.size();
    }
    return false;
}

std::wstring buildChatCompletionsUrl(const std::wstring& rawBase) {
    std::wstring url = trimW(rawBase);
    while (!url.empty() && url.back() == L'/') url.pop_back();
    if (url.empty()) return {};
    const std::wstring suffix = L"/chat/completions";
    if (url.size() >= suffix.size() &&
        _wcsicmp(url.c_str() + url.size() - suffix.size(), suffix.c_str()) == 0) {
        return url;
    }
    return url + suffix;
}

std::wstring replaceAllW(std::wstring s, const std::wstring& from, const std::wstring& to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::wstring::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

// 优先按 [T_0]...[/T_0] 成对闭合标签精准提取，兼容兜底 [1] 编号或纯换行拆分
std::vector<std::wstring> parseTaggedLines(const std::wstring& content, size_t expectedCount) {
    std::vector<std::wstring> out(expectedCount);
    if (expectedCount == 0) return out;

    size_t matchedTagged = 0;
    for (size_t i = 0; i < expectedCount; ++i) {
        const std::wstring openTag = L"[T_" + std::to_wstring(i) + L"]";
        const std::wstring closeTag = L"[/T_" + std::to_wstring(i) + L"]";
        size_t p0 = content.find(openTag);
        if (p0 == std::wstring::npos) continue;
        p0 += openTag.size();
        size_t p1 = content.find(closeTag, p0);
        if (p1 == std::wstring::npos) {
            // 兜底：若模型省略了闭合标签，截到下一个 [T_ 标签前
            size_t nextOpen = content.find(L"[T_", p0);
            p1 = (nextOpen == std::wstring::npos) ? content.size() : nextOpen;
        }
        out[i] = trimW(content.substr(p0, p1 - p0));
        ++matchedTagged;
    }
    if (matchedTagged > 0) {
        return out;
    }

    if (expectedCount == 1) {
        std::wstring s = trimW(content);
        if (s.size() >= 4 && s[0] == L'[' && s[1] == L'1' && s[2] == L']') {
            s = trimW(s.substr(3));
        }
        out[0] = s;
        return out;
    }

    std::vector<std::wstring> rawLines;
    size_t pos = 0;
    while (pos <= content.size()) {
        size_t nl = content.find(L'\n', pos);
        std::wstring ln = (nl == std::wstring::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        ln = trimW(ln);
        if (!ln.empty()) rawLines.push_back(ln);
        if (nl == std::wstring::npos) break;
        pos = nl + 1;
    }
    for (size_t i = 0; i < expectedCount && i < rawLines.size(); ++i) {
        out[i] = rawLines[i];
    }
    if (rawLines.size() > expectedCount) {
        for (size_t i = expectedCount; i < rawLines.size(); ++i) {
            if (!out[expectedCount - 1].empty()) out[expectedCount - 1] += L" ";
            out[expectedCount - 1] += rawLines[i];
        }
    }
    return out;
}

} // namespace

std::wstring defaultTranslateBaseUrl(int provider) {
    switch (provider) {
    case TranslateBilibili: return L"https://index-translate.bilibili.com/v1";
    case TranslateDoubao:   return L"https://ark.cn-beijing.volces.com/api/v3";
    default:                return {};
    }
}

std::wstring defaultTranslateModel(int provider) {
    switch (provider) {
    case TranslateBilibili: return L"Index-Translate-35B-A3B";
    case TranslateDoubao:   return L"doubao-seed-translation-250915";
    default:                return {};
    }
}

std::wstring defaultTranslatePrompt() {
    return L"你是专业翻译引擎。仅输出译文，严禁任何前缀（如“翻译：”）、开场白、解释语或结束语。\n\n"
           L"【翻译任务】\n"
           L"将 {{SOURCE_LANGUAGE}} 翻译为 {{TARGET_LANGUAGE}}。\n\n"
           L"【执行规则】\n"
           L"标记限制：绝对保留所有 [T_0]...[/T_0] 标记及其顺序。仅翻译标记内的文本，严禁增删、重排或修改任何标签结构。\n"
           L"纯净语种：译文必须 100% 采用 {{TARGET_LANGUAGE}}，绝不混杂 {{SOURCE_LANGUAGE}}。全文无遗漏。\n"
           L"原样保留：专有名词、品牌名、代码片段、技术标准、数字、日期、单位及占位符一律原样输出。\n"
           L"智能纠错：若判断原文存在 OCR 识别错误，请自动还原正确语义后进行翻译，准确传达原文语气与风格。\n\n"
           L"【格式示例 · 只示意标记的位置，与目标语种无关】\n"
           L"输入：[T_0]你好。[/T_0][T_1]谢谢。[/T_1]\n"
           L"输出：[T_0]Hello.[/T_0][T_1]Thank you.[/T_1]";
}

bool validateTranslateReady(const AppSettings& settings, std::wstring& outErr) {
    if (settings.translateProvider == TranslateOffline) {
        std::wstring dir, err;
        if (!ensurePackReady("translate", dir, &err)) {
            outErr = err.empty() ? getTranslateMissingHint() : err;
            return false;
        }
        return true;
    }
    const auto& prof = settings.onlineProfile(settings.translateProvider);
    std::wstring baseUrl = trimW(prof.baseUrl);
    if (baseUrl.empty()) baseUrl = defaultTranslateBaseUrl(settings.translateProvider);
    std::wstring model = trimW(prof.model);
    if (model.empty()) model = defaultTranslateModel(settings.translateProvider);
    std::wstring apiKey = trimW(prof.apiKey);

    if (buildChatCompletionsUrl(baseUrl).empty()) {
        outErr = L"请先在「设置 → 翻译」中填写接口地址（Base URL）";
        return false;
    }
    if (model.empty()) {
        outErr = L"请先在「设置 → 翻译」中填写模型名称（Model）";
        return false;
    }
    if (settings.translateProvider == TranslateDoubao && apiKey.empty()) {
        outErr = L"豆包在线翻译需要填写火山方舟 API Key，请前往「设置 → 翻译」配置";
        return false;
    }
    return true;
}

TranslateBatchResult translateOnlineBatch(const AppSettings& settings,
                                          const std::vector<std::wstring>& inputLines,
                                          const std::wstring& reqSrc,
                                          const std::wstring& reqTgt) {
    TranslateBatchResult res;
    if (inputLines.empty()) {
        res.error = L"待翻译文本为空";
        return res;
    }

    const auto& prof = settings.onlineProfile(settings.translateProvider);
    std::wstring baseUrl = trimW(prof.baseUrl);
    if (baseUrl.empty()) baseUrl = defaultTranslateBaseUrl(settings.translateProvider);
    std::wstring model = trimW(prof.model);
    if (model.empty()) model = defaultTranslateModel(settings.translateProvider);
    std::wstring apiKey = trimW(prof.apiKey);

    std::wstring fullUrl = buildChatCompletionsUrl(baseUrl);
    if (fullUrl.empty()) {
        res.error = L"请先在「设置 → 翻译」中填写接口地址（Base URL）";
        return res;
    }
    if (model.empty()) {
        res.error = L"请先在「设置 → 翻译」中填写模型名称（Model）";
        return res;
    }
    if (settings.translateProvider == TranslateDoubao && apiKey.empty()) {
        res.error = L"豆包在线翻译需要填写火山方舟 API Key，请前往「设置 → 翻译」配置";
        return res;
    }

    std::wstring joined;
    for (const auto& l : inputLines) {
        if (!joined.empty()) joined += L"\n";
        joined += l;
    }
    const std::wstring pair = resolveTranslatePair(joined, reqSrc, reqTgt);
    res.direction = pair;
    const bool toEnglish = (pair == L"zh-en");
    const std::wstring srcLangLabel = toEnglish ? L"中文" : L"外语（自动检测）";
    const std::wstring tgtLangLabel = toEnglish ? L"英文 (English)" : L"简体中文";

    std::wstring promptTpl = trimW(settings.translatePrompt);
    if (promptTpl.empty()) promptTpl = defaultTranslatePrompt();
    std::wstring sysPrompt = replaceAllW(replaceAllW(promptTpl, L"{{SOURCE_LANGUAGE}}", srcLangLabel),
                                         L"{{TARGET_LANGUAGE}}", tgtLangLabel);

    std::wstring userPrompt;
    for (size_t i = 0; i < inputLines.size(); ++i) {
        userPrompt += L"[T_" + std::to_wstring(i) + L"]" + inputLines[i] + L"[/T_" + std::to_wstring(i) + L"]";
    }

    std::string body =
        "{\"model\":\"" + jsonEscape(wideToUtf8(model)) + "\","
        "\"temperature\":0.1,"
        "\"messages\":["
        "{\"role\":\"system\",\"content\":\"" + jsonEscape(wideToUtf8(sysPrompt)) + "\"},"
        "{\"role\":\"user\",\"content\":\"" + jsonEscape(wideToUtf8(userPrompt)) + "\"}"
        "]}";

    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[1024]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = ARRAYSIZE(hostBuf);
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = ARRAYSIZE(pathBuf);
    if (!WinHttpCrackUrl(fullUrl.c_str(), static_cast<DWORD>(fullUrl.size()), 0, &uc) ||
        uc.dwHostNameLength == 0) {
        res.error = L"翻译接口地址格式无效，请检查 Base URL";
        return res;
    }

    const auto t0 = std::chrono::steady_clock::now();

    HINTERNET hSession = WinHttpOpen(
        L"Index-Translate-Client/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!hSession) {
        res.error = L"无法初始化系统网络组件（WinHTTP）";
        return res;
    }
    WinHttpSetTimeouts(hSession, 8000, 8000, 15000, 20000);

    HINTERNET hConnect = WinHttpConnect(hSession, hostBuf, uc.nPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        res.error = L"无法连接到翻译服务器，请检查网络或接口地址";
        return res;
    }

    const DWORD reqFlags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    const wchar_t* reqPath = (uc.dwUrlPathLength > 0) ? pathBuf : L"/";
    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect, L"POST", reqPath, nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, reqFlags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        res.error = L"创建在线翻译请求失败";
        return res;
    }

    std::wstring headers = L"Content-Type: application/json\r\n";
    if (!apiKey.empty()) {
        headers += L"Authorization: Bearer " + apiKey + L"\r\n";
    } else if (settings.translateProvider == TranslateBilibili) {
        headers += L"Authorization: Bearer none\r\n";
    }

    BOOL ok = WinHttpSendRequest(
        hRequest,
        headers.c_str(), static_cast<DWORD>(headers.size()),
        const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
        static_cast<DWORD>(body.size()), 0);
    if (ok) ok = WinHttpReceiveResponse(hRequest, nullptr);

    if (!ok) {
        const DWORD gle = GetLastError();
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        if (gle == ERROR_WINHTTP_TIMEOUT) {
            res.error = L"在线翻译请求超时，请检查网络连接或稍后重试";
        } else {
            res.error = L"在线翻译网络请求失败（错误码 " + std::to_wstring(gle) + L"）";
        }
        return res;
    }

    DWORD statusCode = 0;
    DWORD scSize = sizeof(statusCode);
    WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &scSize, WINHTTP_NO_HEADER_INDEX);

    std::string respBody;
    constexpr size_t kMaxRespBytes = 4 * 1024 * 1024;
    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hRequest, &avail) || avail == 0) break;
        if (respBody.size() + avail > kMaxRespBytes) break;
        size_t oldSz = respBody.size();
        respBody.resize(oldSz + avail);
        DWORD got = 0;
        if (!WinHttpReadData(hRequest, respBody.data() + oldSz, avail, &got) || got == 0) {
            respBody.resize(oldSz);
            break;
        }
        respBody.resize(oldSz + got);
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);

    res.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    if (statusCode < 200 || statusCode >= 300) {
        std::string errMsg;
        extractJsonStringField(respBody, "message", 0, errMsg);
        if (statusCode == 401 || statusCode == 403) {
            res.error = L"在线翻译鉴权失败（HTTP " + std::to_wstring(statusCode) + L"），请检查 API Key";
        } else if (statusCode == 404) {
            res.error = L"翻译接口或模型不存在（HTTP 404），请检查 Base URL 与 Model";
        } else if (statusCode == 429) {
            res.error = L"在线翻译请求过于频繁或额度不足（HTTP 429）";
        } else {
            res.error = L"在线翻译服务返回错误（HTTP " + std::to_wstring(statusCode) + L"）";
        }
        if (!errMsg.empty()) {
            std::wstring wErr = utf8ToWide(errMsg);
            if (wErr.size() > 160) wErr.resize(160);
            res.error += L"：" + wErr;
        }
        return res;
    }

    size_t searchFrom = respBody.find("\"choices\"");
    if (searchFrom == std::string::npos) searchFrom = 0;
    size_t msgPos = respBody.find("\"message\"", searchFrom);
    if (msgPos != std::string::npos) searchFrom = msgPos;

    std::string contentUtf8;
    if (!extractJsonStringField(respBody, "content", searchFrom, contentUtf8)) {
        res.error = L"在线翻译响应格式异常，未解析到译文内容";
        return res;
    }

    std::wstring contentW = utf8ToWide(contentUtf8);
    res.lines = parseTaggedLines(contentW, inputLines.size());
    // 若大模型偶发漏掉某行标签，自动回填原文兜底，绝不将原图文字涂白丢失
    for (size_t i = 0; i < inputLines.size() && i < res.lines.size(); ++i) {
        if (res.lines[i].empty() && !inputLines[i].empty()) {
            res.lines[i] = inputLines[i];
        }
    }
    res.ok = true;
    return res;
}

} // namespace yg
