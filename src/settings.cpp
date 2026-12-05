#include "settings.h"
#include <filesystem>
#include <cwctype>

namespace yg {

namespace {

constexpr wchar_t kRunRegPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"YGShot";

std::string wideToUtf8Local(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring getCurrentExePath() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    if (n == 0 || n >= ARRAYSIZE(buf)) return {};
    return std::wstring(buf, n);
}

std::wstring trimW(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && std::iswspace(s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::wstring vkToKeyName(UINT vk) {
    if (vk >= 'A' && vk <= 'Z') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= '0' && vk <= '9') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    switch (vk) {
    case VK_SNAPSHOT: return L"PrtSc";
    case VK_SPACE:    return L"Space";
    case VK_TAB:      return L"Tab";
    case VK_INSERT:   return L"Insert";
    case VK_DELETE:   return L"Delete";
    case VK_HOME:     return L"Home";
    case VK_END:      return L"End";
    case VK_PRIOR:    return L"PgUp";
    case VK_NEXT:     return L"PgDn";
    case VK_UP:       return L"Up";
    case VK_DOWN:     return L"Down";
    case VK_LEFT:     return L"Left";
    case VK_RIGHT:    return L"Right";
    case VK_OEM_3:    return L"`";
    case VK_OEM_MINUS:return L"-";
    case VK_OEM_PLUS: return L"=";
    case VK_OEM_4:    return L"[";
    case VK_OEM_6:    return L"]";
    case VK_OEM_5:    return L"\\";
    case VK_OEM_1:    return L";";
    case VK_OEM_7:    return L"'";
    case VK_OEM_COMMA:return L",";
    case VK_OEM_PERIOD:return L".";
    case VK_OEM_2:    return L"/";
    default:          return {};
    }
}

UINT keyNameToVk(const std::wstring& name) {
    if (name.size() == 1) {
        wchar_t c = static_cast<wchar_t>(std::towupper(name[0]));
        if (c >= L'A' && c <= L'Z') return static_cast<UINT>(c);
        if (c >= L'0' && c <= L'9') return static_cast<UINT>(c);
        switch (c) {
        case L'`':  return VK_OEM_3;
        case L'-':  return VK_OEM_MINUS;
        case L'=':  return VK_OEM_PLUS;
        case L'[':  return VK_OEM_4;
        case L']':  return VK_OEM_6;
        case L'\\': return VK_OEM_5;
        case L';':  return VK_OEM_1;
        case L'\'': return VK_OEM_7;
        case L',':  return VK_OEM_COMMA;
        case L'.':  return VK_OEM_PERIOD;
        case L'/':  return VK_OEM_2;
        default:    return 0;
        }
    }
    if ((name[0] == L'F' || name[0] == L'f') && name.size() <= 3) {
        int f = _wtoi(name.c_str() + 1);
        if (f >= 1 && f <= 12) return static_cast<UINT>(VK_F1 + f - 1);
    }
    if (_wcsicmp(name.c_str(), L"PrtSc") == 0 || _wcsicmp(name.c_str(), L"PrintScreen") == 0) return VK_SNAPSHOT;
    if (_wcsicmp(name.c_str(), L"Space") == 0)  return VK_SPACE;
    if (_wcsicmp(name.c_str(), L"Tab") == 0)    return VK_TAB;
    if (_wcsicmp(name.c_str(), L"Insert") == 0) return VK_INSERT;
    if (_wcsicmp(name.c_str(), L"Delete") == 0) return VK_DELETE;
    if (_wcsicmp(name.c_str(), L"Home") == 0)   return VK_HOME;
    if (_wcsicmp(name.c_str(), L"End") == 0)    return VK_END;
    if (_wcsicmp(name.c_str(), L"PgUp") == 0)   return VK_PRIOR;
    if (_wcsicmp(name.c_str(), L"PgDn") == 0)   return VK_NEXT;
    if (_wcsicmp(name.c_str(), L"Up") == 0)     return VK_UP;
    if (_wcsicmp(name.c_str(), L"Down") == 0)   return VK_DOWN;
    if (_wcsicmp(name.c_str(), L"Left") == 0)   return VK_LEFT;
    if (_wcsicmp(name.c_str(), L"Right") == 0)  return VK_RIGHT;
    return 0;
}

} // namespace

std::wstring getSettingsIniPath() {
    std::wstring exe = getCurrentExePath();
    if (exe.empty()) return L"settings.ini";
    return (std::filesystem::path(exe).parent_path() / L"settings.ini").wstring();
}

std::wstring formatHotkey(const HotkeySpec& hk) {
    if (hk.vk == 0) return {};
    std::wstring key = vkToKeyName(hk.vk);
    if (key.empty()) return {};
    std::wstring out;
    if (hk.mods & MOD_CONTROL) out += L"Ctrl+";
    if (hk.mods & MOD_ALT)     out += L"Alt+";
    if (hk.mods & MOD_SHIFT)   out += L"Shift+";
    if (hk.mods & MOD_WIN)     out += L"Win+";
    out += key;
    return out;
}

bool parseHotkey(const std::wstring& text, HotkeySpec& out) {
    std::wstring t = trimW(text);
    if (t.empty()) {
        out = {};
        return true;
    }
    UINT mods = 0;
    UINT vk = 0;
    size_t pos = 0;
    while (pos <= t.size()) {
        size_t plus = t.find(L'+', pos);
        std::wstring part = trimW(plus == std::wstring::npos ? t.substr(pos) : t.substr(pos, plus - pos));
        if (!part.empty()) {
            if (_wcsicmp(part.c_str(), L"Ctrl") == 0 || _wcsicmp(part.c_str(), L"Control") == 0) {
                mods |= MOD_CONTROL;
            } else if (_wcsicmp(part.c_str(), L"Alt") == 0) {
                mods |= MOD_ALT;
            } else if (_wcsicmp(part.c_str(), L"Shift") == 0) {
                mods |= MOD_SHIFT;
            } else if (_wcsicmp(part.c_str(), L"Win") == 0) {
                mods |= MOD_WIN;
            } else {
                vk = keyNameToVk(part);
            }
        }
        if (plus == std::wstring::npos) break;
        pos = plus + 1;
    }
    if (!isAcceptableHotkey(mods, vk)) return false;
    out = HotkeySpec{ mods, vk };
    return true;
}

bool isAcceptableHotkey(UINT mods, UINT vk) {
    if (vk == 0) return false;
    // 拒绝纯修饰键、Esc、Enter、Backspace
    if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
        vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
        vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
        vk == VK_LWIN || vk == VK_RWIN ||
        vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_BACK) {
        return false;
    }
    if (vkToKeyName(vk).empty()) return false;
    // F1-F12 与 PrintScreen 允许单键或组合键；其他键必须带 Ctrl/Alt/Win（避免影响日常打字）
    bool isFuncOrPrtSc = (vk >= VK_F1 && vk <= VK_F12) || (vk == VK_SNAPSHOT);
    if (!isFuncOrPrtSc && (mods & (MOD_CONTROL | MOD_ALT | MOD_WIN)) == 0) {
        return false;
    }
    return true;
}

AppSettings loadAppSettings() {
    AppSettings s;
    std::wstring ini = getSettingsIniPath();
    HANDLE hf = CreateFileW(ini.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        return s;
    }
    LARGE_INTEGER fsz{};
    std::string raw;
    if (GetFileSizeEx(hf, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart < 1024 * 1024) {
        raw.resize(static_cast<size_t>(fsz.QuadPart));
        DWORD got = 0;
        if (ReadFile(hf, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr)) {
            raw.resize(got);
        } else {
            raw.clear();
        }
    }
    CloseHandle(hf);

    // 兼容 UTF-8 BOM 及 UTF-16 LE（若旧文件由 WritePrivateProfileStringW 写出）
    std::wstring text;
    if (raw.size() >= 2 && static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
        text.assign(reinterpret_cast<const wchar_t*>(raw.data() + 2), (raw.size() - 2) / 2);
    } else {
        size_t off = (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF &&
                      static_cast<uint8_t>(raw[1]) == 0xBB && static_cast<uint8_t>(raw[2]) == 0xBF) ? 3 : 0;
        text = utf8ToWideLocal(raw.substr(off));
    }

    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find(L'\n', pos);
        std::wstring line = (nl == std::wstring::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::wstring::npos) ? text.size() : (nl + 1);
        line = trimW(line);
        if (line.empty() || line[0] == L'#' || line[0] == L';' || line[0] == L'[') continue;
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        std::wstring k = trimW(line.substr(0, eq));
        std::wstring v = trimW(line.substr(eq + 1));

        if (_wcsicmp(k.c_str(), L"lang") == 0) {
            if (!v.empty()) s.langCode = v;
        } else if (_wcsicmp(k.c_str(), L"auto_save_collection") == 0) {
            s.autoSaveCollection = !(_wcsicmp(v.c_str(), L"0") == 0 || _wcsicmp(v.c_str(), L"false") == 0);
        } else if (_wcsicmp(k.c_str(), L"hk_capture") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkCapture = hk;
        } else if (_wcsicmp(k.c_str(), L"hk_canvas") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkCanvas = hk;
        } else if (_wcsicmp(k.c_str(), L"groups") == 0) {
            s.customGroups.clear();
            size_t gp = 0;
            while (gp <= v.size()) {
                size_t bar = v.find(L'|', gp);
                std::wstring item = trimW(bar == std::wstring::npos ? v.substr(gp) : v.substr(gp, bar - gp));
                if (!item.empty()) {
                    bool dup = false;
                    for (const auto& ex : s.customGroups) {
                        if (_wcsicmp(ex.c_str(), item.c_str()) == 0) { dup = true; break; }
                    }
                    if (!dup) s.customGroups.push_back(std::move(item));
                }
                if (bar == std::wstring::npos) break;
                gp = bar + 1;
            }
        }
    }
    return s;
}

bool saveAppSettings(const AppSettings& s) {
    std::wstring ini = getSettingsIniPath();
    std::wstring groupsJoined;
    for (size_t i = 0; i < s.customGroups.size(); ++i) {
        if (i > 0) groupsJoined += L'|';
        groupsJoined += s.customGroups[i];
    }

    std::wstring body =
        L"[YGShot]\r\n"
        L"lang=" + (s.langCode.empty() ? std::wstring(L"auto") : s.langCode) + L"\r\n"
        L"auto_save_collection=" + std::wstring(s.autoSaveCollection ? L"1" : L"0") + L"\r\n"
        L"hk_capture=" + formatHotkey(s.hkCapture) + L"\r\n"
        L"hk_canvas=" + formatHotkey(s.hkCanvas) + L"\r\n"
        L"groups=" + groupsJoined + L"\r\n";

    std::string u8 = "\xEF\xBB\xBF" + wideToUtf8Local(body);
    HANDLE hf = CreateFileW(ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    bool ok = WriteFile(hf, u8.data(), static_cast<DWORD>(u8.size()), &written, nullptr) != FALSE && written == u8.size();
    CloseHandle(hf);
    return ok;
}

bool isAutoStartEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t val[MAX_PATH * 2]{};
    DWORD cb = sizeof(val);
    DWORD type = 0;
    bool enabled = false;
    if (RegQueryValueExW(hKey, kRunValueName, nullptr, &type, reinterpret_cast<BYTE*>(val), &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && val[0] != L'\0') {
        enabled = true;
    }
    RegCloseKey(hKey);
    return enabled;
}

bool setAutoStartEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegPath, 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    LSTATUS st = ERROR_SUCCESS;
    if (enable) {
        std::wstring exe = getCurrentExePath();
        if (exe.empty()) {
            RegCloseKey(hKey);
            return false;
        }
        std::wstring cmd = L"\"" + exe + L"\"";
        st = RegSetValueExW(hKey, kRunValueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(cmd.c_str()),
                            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        st = RegDeleteValueW(hKey, kRunValueName);
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }
    RegCloseKey(hKey);
    return st == ERROR_SUCCESS;
}

} // namespace yg
