#include "settings.h"
#include "lang.h"
#include <filesystem>
#include <cwctype>
#include <mutex>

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

std::wstring vkToKeyName(UINT vk, bool localized) {
    if (vk == VK_LBUTTON) return localized ? std::wstring(tr(StrId::KeyMouseLeft))  : std::wstring(L"LeftClick");
    if (vk == VK_RBUTTON) return localized ? std::wstring(tr(StrId::KeyMouseRight)) : std::wstring(L"RightClick");
    if (vk >= 'A' && vk <= 'Z') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= '0' && vk <= '9') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= VK_F1 && vk <= VK_F12) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Num" + std::to_wstring(vk - VK_NUMPAD0);
    switch (vk) {
    case VK_SNAPSHOT: return L"PrtSc";
    case VK_SPACE:    return L"Space";
    case VK_TAB:      return L"Tab";
    case VK_CAPITAL:  return L"CapsLock";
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
    case VK_MULTIPLY: return L"Num*";
    case VK_ADD:      return L"Num+";
    case VK_SUBTRACT: return L"Num-";
    case VK_DECIMAL:  return L"Num.";
    case VK_DIVIDE:   return L"Num/";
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
    if (name.empty()) return 0;
    if (_wcsicmp(name.c_str(), L"LeftClick") == 0 || _wcsicmp(name.c_str(), L"LMB") == 0 ||
        name == L"左键" || name == L"左鍵") {
        return VK_LBUTTON;
    }
    if (_wcsicmp(name.c_str(), L"RightClick") == 0 || _wcsicmp(name.c_str(), L"RMB") == 0 ||
        name == L"右键" || name == L"右鍵") {
        return VK_RBUTTON;
    }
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
    if (name.size() == 4 && _wcsnicmp(name.c_str(), L"Num", 3) == 0) {
        if (name[3] >= L'0' && name[3] <= L'9') return static_cast<UINT>(VK_NUMPAD0 + (name[3] - L'0'));
        if (name[3] == L'*') return VK_MULTIPLY;
        if (name[3] == L'+') return VK_ADD;
        if (name[3] == L'-') return VK_SUBTRACT;
        if (name[3] == L'.') return VK_DECIMAL;
        if (name[3] == L'/') return VK_DIVIDE;
    }
    if (_wcsicmp(name.c_str(), L"PrtSc") == 0 || _wcsicmp(name.c_str(), L"PrintScreen") == 0) return VK_SNAPSHOT;
    if (_wcsicmp(name.c_str(), L"Space") == 0)    return VK_SPACE;
    if (_wcsicmp(name.c_str(), L"Tab") == 0)      return VK_TAB;
    if (_wcsicmp(name.c_str(), L"CapsLock") == 0) return VK_CAPITAL;
    if (_wcsicmp(name.c_str(), L"Insert") == 0)   return VK_INSERT;
    if (_wcsicmp(name.c_str(), L"Delete") == 0)   return VK_DELETE;
    if (_wcsicmp(name.c_str(), L"Home") == 0)     return VK_HOME;
    if (_wcsicmp(name.c_str(), L"End") == 0)      return VK_END;
    if (_wcsicmp(name.c_str(), L"PgUp") == 0)     return VK_PRIOR;
    if (_wcsicmp(name.c_str(), L"PgDn") == 0)     return VK_NEXT;
    if (_wcsicmp(name.c_str(), L"Up") == 0)       return VK_UP;
    if (_wcsicmp(name.c_str(), L"Down") == 0)     return VK_DOWN;
    if (_wcsicmp(name.c_str(), L"Left") == 0)     return VK_LEFT;
    if (_wcsicmp(name.c_str(), L"Right") == 0)    return VK_RIGHT;
    return 0;
}

std::wstring formatHotkeyImpl(const HotkeySpec& hk, bool localized) {
    if (hk.empty()) return {};
    std::vector<std::wstring> parts;
    if (hk.mods & MOD_CONTROL) parts.push_back(L"Ctrl");
    if (hk.mods & MOD_ALT)     parts.push_back(L"Alt");
    if (hk.mods & MOD_SHIFT)   parts.push_back(L"Shift");
    if (hk.mods & MOD_WIN)     parts.push_back(L"Win");
    for (UINT k : { hk.vk, hk.vk2, hk.vk3 }) {
        if (k == 0) continue;
        std::wstring nm = vkToKeyName(k, localized);
        if (nm.empty()) return {};
        parts.push_back(std::move(nm));
    }
    std::wstring out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += L"+";
        out += parts[i];
    }
    return out;
}

} // namespace

std::wstring getSettingsIniPath() {
    std::wstring exe = getCurrentExePath();
    if (exe.empty()) return L"settings.ini";
    return (std::filesystem::path(exe).parent_path() / L"settings.ini").wstring();
}

UINT modBitFromVk(UINT vk) {
    switch (vk) {
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return MOD_CONTROL;
    case VK_MENU:    case VK_LMENU:    case VK_RMENU:    return MOD_ALT;
    case VK_SHIFT:   case VK_LSHIFT:   case VK_RSHIFT:   return MOD_SHIFT;
    case VK_LWIN:    case VK_RWIN:                       return MOD_WIN;
    default: return 0;
    }
}

bool isMouseHotkeyVk(UINT vk) {
    return vk == VK_LBUTTON || vk == VK_RBUTTON;
}

bool isSupportedHotkeyVk(UINT vk) {
    if (vk == 0 || modBitFromVk(vk) != 0) return false;
    if (vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_BACK) return false;
    return !vkToKeyName(vk, false).empty();
}

bool normalizeHotkey(HotkeySpec& hk) {
    hk.mods &= (MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN);
    std::vector<UINT> kbKeys;
    UINT mouseKey = 0;
    for (UINT k : { hk.vk, hk.vk2, hk.vk3 }) {
        if (k == 0) continue;
        if (UINT mb = modBitFromVk(k)) {
            hk.mods |= mb;
            continue;
        }
        if (isMouseHotkeyVk(k)) {
            if (mouseKey != 0 && mouseKey != k) return false; // 最多允许 1 个鼠标键
            mouseKey = k;
            continue;
        }
        if (!isSupportedHotkeyVk(k)) return false;
        if (std::find(kbKeys.begin(), kbKeys.end(), k) == kbKeys.end()) {
            kbKeys.push_back(k);
        }
    }
    std::sort(kbKeys.begin(), kbKeys.end());
    std::vector<UINT> ordered = kbKeys;
    if (mouseKey != 0) ordered.push_back(mouseKey);

    int total = hk.modCount() + static_cast<int>(ordered.size());
    if (total < 1 || total > 3) return false;
    // 禁止单独绑定纯鼠标左键/右键，必须至少搭配 1 个键盘键
    if (mouseKey != 0 && total < 2) return false;

    hk.vk  = ordered.size() > 0 ? ordered[0] : 0;
    hk.vk2 = ordered.size() > 1 ? ordered[1] : 0;
    hk.vk3 = ordered.size() > 2 ? ordered[2] : 0;
    return true;
}

int hotkeyConflictKind(const AppSettings& s, const HotkeySpec& hk, const HotkeySpec* self) {
    if (hk.empty()) return 0;

    // 1) 软件内查重：这几个热键由主线程 RegisterHotKey 持有，撞了就是硬冲突（对方注册失败）。
    //    跳过「调用方传进来的就是这一项」的情况，否则自己和自己比必然判重。
    for (const HotkeySpec* other : { &s.hkCapture, &s.hkCanvas, &s.hkCanvasPass, &s.hkRecord, &s.hkZoomMark }) {
        if (other == &hk || (self && other == self)) continue;
        if (!other->empty() && *other == hk) return 1;
    }

    // 2) 钩子专属组合（纯修饰键 / 多非修饰键 / 键盘+鼠标键）系统无法注册，探测不了，只做查重
    if (!hk.canUseRegisterHotKey()) return 0;
    if (modBitFromVk(hk.vk) != 0) return 0; // 主键本身是修饰键（纯修饰键组合）

    // 3) 系统级占用试探
    return hotkeyTakenByOtherApp(hk) ? 2 : 0;
}

// 快捷键「系统保留 / 通用常用键」分类（参考 SnowAir WinSettingHotkeys.cpp 的 system/common 列表）
// 返回 0=无 / 1=通用常用键（橙色提醒，允许保存） / 2=系统保留（红色禁用，禁止保存）
int hotkeyReservedClass(const HotkeySpec& hk) {
    if (hk.empty() || hk.hasMouse() || hk.keyCount() != 1) return 0;
    struct Entry { UINT mods; UINT vk; };
    static constexpr Entry kCommon[] = {
        { MOD_CONTROL, 'C' }, { MOD_CONTROL, 'V' }, { MOD_CONTROL, 'X' },
        { MOD_CONTROL, 'Z' }, { MOD_CONTROL, 'Y' }, { MOD_CONTROL, 'A' },
        { MOD_CONTROL, 'S' },
    };
    static constexpr Entry kSystem[] = {
        { MOD_CONTROL | MOD_ALT,   VK_DELETE }, // Ctrl+Alt+Delete
        { MOD_CONTROL | MOD_SHIFT, VK_ESCAPE }, // Ctrl+Shift+Esc
        { MOD_CONTROL,             VK_ESCAPE }, // Ctrl+Esc
        { MOD_ALT,                 VK_TAB    }, // Alt+Tab
        { MOD_ALT,                 VK_ESCAPE }, // Alt+Esc
        { MOD_ALT,                 VK_F4     }, // Alt+F4
        { MOD_WIN, 'L' }, { MOD_WIN, 'D' }, { MOD_WIN, 'E' },
        { MOD_WIN, 'R' }, { MOD_WIN, VK_TAB },
    };
    for (const auto& e : kSystem) {
        if (hk.mods == e.mods && hk.vk == e.vk) return 2;
    }
    for (const auto& e : kCommon) {
        if (hk.mods == e.mods && hk.vk == e.vk) return 1;
    }
    return 0;
}

bool hotkeyTakenByOtherApp(const HotkeySpec& hk) {
    if (hk.empty() || !hk.canUseRegisterHotKey() || modBitFromVk(hk.vk) != 0) return false;
    // 注册成功后立刻注销，不改变任何持久状态。
    // id 固定，探测后必须注销，否则同一 id 再次注册会一直失败。
    constexpr int kProbeId = 0x4A11;
    MSG msg{};
    PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE); // 确保本线程有消息队列（CLI 场景也成立）
    if (RegisterHotKey(nullptr, kProbeId, hk.mods, hk.vk)) {
        UnregisterHotKey(nullptr, kProbeId);
        return false;
    }
    // 只有"已被注册"才算冲突；其它失败（会话限制、线程无队列等）不误报
    return GetLastError() == ERROR_HOTKEY_ALREADY_REGISTERED;
}

std::wstring formatHotkey(const HotkeySpec& hk) {
    return formatHotkeyImpl(hk, true);
}

std::wstring formatHotkeyIni(const HotkeySpec& hk) {
    return formatHotkeyImpl(hk, false);
}

bool parseHotkey(const std::wstring& text, HotkeySpec& out) {
    std::wstring t = trimW(text);
    if (t.empty()) {
        out = {};
        return true;
    }
    HotkeySpec hk{};
    UINT rawKeys[4]{};
    int rawCnt = 0;
    size_t pos = 0;
    while (pos <= t.size()) {
        size_t tokStart = pos;
        while (tokStart < t.size() && (t[tokStart] == L' ' || t[tokStart] == L'\t')) ++tokStart;
        size_t plus = t.find(L'+', tokStart);
        // 特判 Num+（加号本身是键名的一部分，需跳到其后的下一个分隔 '+'）
        if (plus != std::wstring::npos && plus == tokStart + 3 &&
            _wcsnicmp(t.c_str() + tokStart, L"Num", 3) == 0) {
            plus = t.find(L'+', plus + 1);
        }
        std::wstring part = trimW(plus == std::wstring::npos ? t.substr(tokStart) : t.substr(tokStart, plus - tokStart));
        if (!part.empty()) {
            if (_wcsicmp(part.c_str(), L"Ctrl") == 0 || _wcsicmp(part.c_str(), L"Control") == 0) {
                hk.mods |= MOD_CONTROL;
            } else if (_wcsicmp(part.c_str(), L"Alt") == 0) {
                hk.mods |= MOD_ALT;
            } else if (_wcsicmp(part.c_str(), L"Shift") == 0) {
                hk.mods |= MOD_SHIFT;
            } else if (_wcsicmp(part.c_str(), L"Win") == 0) {
                hk.mods |= MOD_WIN;
            } else {
                UINT k = keyNameToVk(part);
                if (k == 0 || rawCnt >= 3) return false;
                rawKeys[rawCnt++] = k;
            }
        }
        if (plus == std::wstring::npos) break;
        pos = plus + 1;
    }
    hk.vk  = rawCnt > 0 ? rawKeys[0] : 0;
    hk.vk2 = rawCnt > 1 ? rawKeys[1] : 0;
    hk.vk3 = rawCnt > 2 ? rawKeys[2] : 0;
    if (!normalizeHotkey(hk)) return false;
    out = hk;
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

    std::wstring legacyTransUrl, legacyTransModel, legacyTransKey;
    bool hasNewTransProfileKey = false;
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
        } else if (_wcsicmp(k.c_str(), L"smart_selection") == 0) {
            s.smartSelection = (_wcsicmp(v.c_str(), L"1") == 0 || _wcsicmp(v.c_str(), L"true") == 0);
        } else if (_wcsicmp(k.c_str(), L"ocr_display_mode") == 0) {
            s.ocrOverlayMode = (_wcsicmp(v.c_str(), L"overlay") == 0 || _wcsicmp(v.c_str(), L"1") == 0);
        } else if (_wcsicmp(k.c_str(), L"hk_capture") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkCapture = hk;
        } else if (_wcsicmp(k.c_str(), L"hk_canvas") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkCanvas = hk;
        } else if (_wcsicmp(k.c_str(), L"hk_canvas_pass") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkCanvasPass = hk;
        } else if (_wcsicmp(k.c_str(), L"hk_record") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkRecord = hk;
        } else if (_wcsicmp(k.c_str(), L"hk_zoom_mark") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkZoomMark = hk;
        } else if (_wcsicmp(k.c_str(), L"hk_pin_clipboard") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkPinClipboard = hk;
        } else if (_wcsicmp(k.c_str(), L"hk_collection") == 0) {
            HotkeySpec hk{};
            if (parseHotkey(v, hk)) s.hkCollection = hk;
        } else if (_wcsicmp(k.c_str(), L"rec_resolution") == 0) {
            s.recResolution = std::clamp(_wtoi(v.c_str()), 0, 2);
        } else if (_wcsicmp(k.c_str(), L"rec_fps") == 0) {
            int f = _wtoi(v.c_str());
            s.recFps = (f == 30 || f == 60 || f == 120) ? f : 30;
        } else if (_wcsicmp(k.c_str(), L"rec_encoder") == 0) {
            s.recEncoder = std::clamp(_wtoi(v.c_str()), 0, 1);
        } else if (_wcsicmp(k.c_str(), L"rec_quality") == 0) {
            s.recQuality = std::clamp(_wtoi(v.c_str()), 10, 100);
        } else if (_wcsicmp(k.c_str(), L"rec_capture_api") == 0) {
            s.recCaptureApi = std::clamp(_wtoi(v.c_str()), 0, 2);
        } else if (_wcsicmp(k.c_str(), L"gif_resolution") == 0) {
            s.gifResolution = std::clamp(_wtoi(v.c_str()), 0, 2);
        } else if (_wcsicmp(k.c_str(), L"gif_fps") == 0) {
            int f = _wtoi(v.c_str());
            s.gifFps = (f == 10 || f == 15 || f == 20) ? f : 10;
        } else if (_wcsicmp(k.c_str(), L"rec_format") == 0) {
            s.recFormat = std::clamp(_wtoi(v.c_str()), 0, 1);
        } else if (_wcsicmp(k.c_str(), L"rec_sys_audio") == 0) {
            s.recSysAudio = !(_wcsicmp(v.c_str(), L"0") == 0 || _wcsicmp(v.c_str(), L"false") == 0);
        } else if (_wcsicmp(k.c_str(), L"rec_mic_audio") == 0) {
            s.recMicAudio = !(_wcsicmp(v.c_str(), L"0") == 0 || _wcsicmp(v.c_str(), L"false") == 0);
        } else if (_wcsicmp(k.c_str(), L"rec_camera") == 0) {
            s.recCamera = (_wcsicmp(v.c_str(), L"1") == 0 || _wcsicmp(v.c_str(), L"true") == 0);
        } else if (_wcsicmp(k.c_str(), L"rec_cam_device") == 0) {
            s.recCamDeviceId = v;
        } else if (_wcsicmp(k.c_str(), L"rec_cam_style") == 0) {
            s.recCamStyle = std::clamp(_wtoi(v.c_str()), 0, 2);
        } else if (_wcsicmp(k.c_str(), L"rec_cam_mirror") == 0) {
            s.recCamMirror = !(_wcsicmp(v.c_str(), L"0") == 0 || _wcsicmp(v.c_str(), L"false") == 0);
        } else if (_wcsicmp(k.c_str(), L"rec_cam_pos") == 0) {
            s.recCamPos = std::clamp(_wtoi(v.c_str()), 0, 7);
        } else if (_wcsicmp(k.c_str(), L"rec_cam_size") == 0) {
            s.recCamSizePct = std::clamp(_wtoi(v.c_str()), 12, 36);
        } else if (_wcsicmp(k.c_str(), L"rec_cam_auto_avoid") == 0) {
            s.recCamAutoAvoid = !(_wcsicmp(v.c_str(), L"0") == 0 || _wcsicmp(v.c_str(), L"false") == 0);
        } else if (_wcsicmp(k.c_str(), L"rec_window_follow") == 0) {
            s.recWindowFollow = (_wcsicmp(v.c_str(), L"1") == 0 || _wcsicmp(v.c_str(), L"true") == 0);
        } else if (_wcsicmp(k.c_str(), L"rec_bar_in_capture") == 0) {
            s.recBarInCapture = (_wcsicmp(v.c_str(), L"1") == 0 || _wcsicmp(v.c_str(), L"true") == 0);
        } else if (_wcsicmp(k.c_str(), L"rec_save_dir") == 0) {
            // 迁移旧版默认 <USERPROFILE>\Videos\YGShot 到新版 <exeDir>\Recordings
            if (v.size() >= 14 && _wcsicmp(v.c_str() + v.size() - 14, L"\\Videos\\YGShot") == 0) {
                s.recSaveDir = getDefaultRecordSaveDir();
            } else {
                s.recSaveDir = v;
            }
        } else if (_wcsicmp(k.c_str(), L"zoom_easing") == 0) {
            s.zoomEasing = std::clamp(_wtoi(v.c_str()), 0, 2);
        } else if (_wcsicmp(k.c_str(), L"zoom_smooth_connect") == 0) {
            s.zoomSmoothConnect = !(_wcsicmp(v.c_str(), L"0") == 0 || _wcsicmp(v.c_str(), L"false") == 0);
        } else if (_wcsicmp(k.c_str(), L"zoom_follow_smooth") == 0) {
            s.zoomFollowSmooth = std::clamp(_wtoi(v.c_str()), 0, 100);
        } else if (_wcsicmp(k.c_str(), L"zoom_motion_blur") == 0) {
            s.zoomMotionBlur = std::clamp(_wtoi(v.c_str()), 0, 100);
        } else if (_wcsicmp(k.c_str(), L"editor_click_ripples") == 0) {
            s.editorClickRipples = (_wcsicmp(v.c_str(), L"1") == 0 || _wcsicmp(v.c_str(), L"true") == 0);
        } else if (_wcsicmp(k.c_str(), L"editor_key_osd") == 0) {
            s.editorKeyOsd = (_wcsicmp(v.c_str(), L"1") == 0 || _wcsicmp(v.c_str(), L"true") == 0);
        } else if (_wcsicmp(k.c_str(), L"translate_provider") == 0) {
            s.translateProvider = std::clamp(_wtoi(v.c_str()), 0, 3);
        } else if (_wcsicmp(k.c_str(), L"translate_bili_url") == 0) {
            s.translateProfiles[0].baseUrl = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_bili_model") == 0) {
            s.translateProfiles[0].model = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_bili_key") == 0) {
            s.translateProfiles[0].apiKey = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_doubao_url") == 0) {
            s.translateProfiles[1].baseUrl = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_doubao_model") == 0) {
            s.translateProfiles[1].model = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_doubao_key") == 0) {
            s.translateProfiles[1].apiKey = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_custom_url") == 0) {
            s.translateProfiles[2].baseUrl = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_custom_model") == 0) {
            s.translateProfiles[2].model = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_custom_key") == 0) {
            s.translateProfiles[2].apiKey = v; hasNewTransProfileKey = true;
        } else if (_wcsicmp(k.c_str(), L"translate_base_url") == 0) {
            legacyTransUrl = v;
        } else if (_wcsicmp(k.c_str(), L"translate_model") == 0) {
            legacyTransModel = v;
        } else if (_wcsicmp(k.c_str(), L"translate_api_key") == 0) {
            legacyTransKey = v;
        } else if (_wcsicmp(k.c_str(), L"translate_prompt") == 0) {
            // 还原 INI 中转义的 \n 与 \\ 
            std::wstring decoded;
            decoded.reserve(v.size());
            for (size_t i = 0; i < v.size(); ++i) {
                if (v[i] == L'\\' && i + 1 < v.size()) {
                    if (v[i + 1] == L'n') { decoded.push_back(L'\n'); ++i; continue; }
                    if (v[i + 1] == L'\\') { decoded.push_back(L'\\'); ++i; continue; }
                }
                decoded.push_back(v[i]);
            }
            s.translatePrompt = std::move(decoded);
        } else if (_wcsicmp(k.c_str(), L"groups") == 0) {
            s.customGroups.clear();
            auto pushGroup = [&](const std::wstring& raw) {
                std::wstring item = trimW(raw);
                if (item.empty()) return;
                for (const auto& ex : s.customGroups) {
                    if (_wcsicmp(ex.c_str(), item.c_str()) == 0) return;
                }
                s.customGroups.push_back(std::move(item));
            };
            std::wstring cur;
            for (size_t gp = 0; gp < v.size(); ++gp) {
                if (v[gp] == L'\\' && gp + 1 < v.size() && (v[gp + 1] == L'|' || v[gp + 1] == L'\\')) {
                    cur.push_back(v[++gp]);
                } else if (v[gp] == L'|') {
                    pushGroup(cur);
                    cur.clear();
                } else {
                    cur.push_back(v[gp]);
                }
            }
            pushGroup(cur);
        }
    }
    if (!hasNewTransProfileKey && s.translateProvider >= 1 && s.translateProvider <= 3 &&
        (!legacyTransUrl.empty() || !legacyTransModel.empty() || !legacyTransKey.empty())) {
        auto& prof = s.onlineProfile(s.translateProvider);
        if (!legacyTransUrl.empty()) prof.baseUrl = legacyTransUrl;
        if (!legacyTransModel.empty()) prof.model = legacyTransModel;
        if (!legacyTransKey.empty()) prof.apiKey = legacyTransKey;
    }
    return s;
}

namespace {
// 配置写盘失败（最常见原因是 exe 被放在 Program Files 等只读目录）
// 每次运行只提示一次：设置页拖滑块、剪辑器调缩放都会高频保存，否则会连弹。
void notifySettingsSaveFailedOnce() {
    static bool warned = false;
    if (warned) return;
    warned = true;
    MessageBoxW(nullptr, tr(StrId::SettingsSaveFail), kAppName, MB_OK | MB_ICONWARNING | MB_TOPMOST);
}
} // namespace

bool saveAppSettings(const AppSettings& s) {
    std::wstring ini = getSettingsIniPath();
    std::wstring groupsJoined;
    for (size_t i = 0; i < s.customGroups.size(); ++i) {
        if (i > 0) groupsJoined += L'|';
        for (wchar_t ch : s.customGroups[i]) {
            if (ch == L'\r' || ch == L'\n') continue;
            if (ch == L'\\' || ch == L'|') groupsJoined.push_back(L'\\');
            groupsJoined.push_back(ch);
        }
    }

    std::wstring promptEsc;
    promptEsc.reserve(s.translatePrompt.size() + 16);
    for (wchar_t ch : s.translatePrompt) {
        if (ch == L'\r') continue;
        if (ch == L'\n') promptEsc += L"\\n";
        else if (ch == L'\\') promptEsc += L"\\\\";
        else promptEsc.push_back(ch);
    }

    std::wstring body =
        L"[YGShot]\r\n"
        L"lang=" + (s.langCode.empty() ? std::wstring(L"auto") : s.langCode) + L"\r\n"
        L"auto_save_collection=" + std::wstring(s.autoSaveCollection ? L"1" : L"0") + L"\r\n"
        L"smart_selection=" + std::wstring(s.smartSelection ? L"1" : L"0") + L"\r\n"
        L"ocr_display_mode=" + std::wstring(s.ocrOverlayMode ? L"overlay" : L"panel") + L"\r\n"
        L"hk_capture=" + formatHotkeyIni(s.hkCapture) + L"\r\n"
        L"hk_canvas=" + formatHotkeyIni(s.hkCanvas) + L"\r\n"
        L"hk_canvas_pass=" + formatHotkeyIni(s.hkCanvasPass) + L"\r\n"
        L"hk_record=" + formatHotkeyIni(s.hkRecord) + L"\r\n"
        L"hk_zoom_mark=" + formatHotkeyIni(s.hkZoomMark) + L"\r\n"
        L"hk_pin_clipboard=" + formatHotkeyIni(s.hkPinClipboard) + L"\r\n"
        L"hk_collection=" + formatHotkeyIni(s.hkCollection) + L"\r\n"
        L"rec_resolution=" + std::to_wstring(s.recResolution) + L"\r\n"
        L"rec_fps=" + std::to_wstring(s.recFps) + L"\r\n"
        L"rec_encoder=" + std::to_wstring(s.recEncoder) + L"\r\n"
        L"rec_quality=" + std::to_wstring(s.recQuality) + L"\r\n"
        L"rec_capture_api=" + std::to_wstring(s.recCaptureApi) + L"\r\n"
        L"gif_resolution=" + std::to_wstring(s.gifResolution) + L"\r\n"
        L"gif_fps=" + std::to_wstring(s.gifFps) + L"\r\n"
        L"rec_format=" + std::to_wstring(s.recFormat) + L"\r\n"
        L"rec_sys_audio=" + std::wstring(s.recSysAudio ? L"1" : L"0") + L"\r\n"
        L"rec_mic_audio=" + std::wstring(s.recMicAudio ? L"1" : L"0") + L"\r\n"
        L"rec_camera=" + std::wstring(s.recCamera ? L"1" : L"0") + L"\r\n"
        L"rec_cam_device=" + s.recCamDeviceId + L"\r\n"
        L"rec_cam_style=" + std::to_wstring(s.recCamStyle) + L"\r\n"
        L"rec_cam_mirror=" + std::wstring(s.recCamMirror ? L"1" : L"0") + L"\r\n"
        L"rec_cam_pos=" + std::to_wstring(s.recCamPos) + L"\r\n"
        L"rec_cam_size=" + std::to_wstring(s.recCamSizePct) + L"\r\n"
        L"rec_cam_auto_avoid=" + std::wstring(s.recCamAutoAvoid ? L"1" : L"0") + L"\r\n"
        L"rec_window_follow=" + std::wstring(s.recWindowFollow ? L"1" : L"0") + L"\r\n"
        L"rec_bar_in_capture=" + std::wstring(s.recBarInCapture ? L"1" : L"0") + L"\r\n"
        L"rec_save_dir=" + s.recSaveDir + L"\r\n"
        L"zoom_easing=" + std::to_wstring(s.zoomEasing) + L"\r\n"
        L"zoom_smooth_connect=" + std::wstring(s.zoomSmoothConnect ? L"1" : L"0") + L"\r\n"
        L"zoom_follow_smooth=" + std::to_wstring(s.zoomFollowSmooth) + L"\r\n"
        L"zoom_motion_blur=" + std::to_wstring(s.zoomMotionBlur) + L"\r\n"
        L"editor_click_ripples=" + std::wstring(s.editorClickRipples ? L"1" : L"0") + L"\r\n"
        L"editor_key_osd=" + std::wstring(s.editorKeyOsd ? L"1" : L"0") + L"\r\n"
        L"translate_provider=" + std::to_wstring(std::clamp(s.translateProvider, 0, 3)) + L"\r\n"
        L"translate_bili_url=" + s.translateProfiles[0].baseUrl + L"\r\n"
        L"translate_bili_model=" + s.translateProfiles[0].model + L"\r\n"
        L"translate_bili_key=" + s.translateProfiles[0].apiKey + L"\r\n"
        L"translate_doubao_url=" + s.translateProfiles[1].baseUrl + L"\r\n"
        L"translate_doubao_model=" + s.translateProfiles[1].model + L"\r\n"
        L"translate_doubao_key=" + s.translateProfiles[1].apiKey + L"\r\n"
        L"translate_custom_url=" + s.translateProfiles[2].baseUrl + L"\r\n"
        L"translate_custom_model=" + s.translateProfiles[2].model + L"\r\n"
        L"translate_custom_key=" + s.translateProfiles[2].apiKey + L"\r\n"
        L"translate_prompt=" + promptEsc + L"\r\n"
        L"groups=" + groupsJoined + L"\r\n";

    std::string u8 = "\xEF\xBB\xBF" + wideToUtf8Local(body);
    // 先写临时文件再原子替换：写到一半崩溃/断电也不会把原配置截断成空文件（与 history.cpp 索引写法一致）
    std::wstring tmp = ini + L".tmp";
    HANDLE hf = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    bool ok = false;
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        ok = WriteFile(hf, u8.data(), static_cast<DWORD>(u8.size()), &written, nullptr) != FALSE && written == u8.size();
        if (ok) FlushFileBuffers(hf); // 内容落盘后再改名，断电也不会留下空配置
        CloseHandle(hf);
        if (ok && !MoveFileExW(tmp.c_str(), ini.c_str(), MOVEFILE_REPLACE_EXISTING)) ok = false;
        if (!ok) DeleteFileW(tmp.c_str());
    }
    if (!ok) notifySettingsSaveFailedOnce();
    return ok;
}

namespace {
std::mutex gActiveSettingsMu;
AppSettings gActiveSettings;
bool gActiveSettingsInited = false;
} // namespace

AppSettings getActiveAppSettings() {
    std::lock_guard<std::mutex> lk(gActiveSettingsMu);
    if (!gActiveSettingsInited) {
        gActiveSettings = loadAppSettings();
        gActiveSettingsInited = true;
    }
    return gActiveSettings;
}

void setActiveAppSettings(const AppSettings& s) {
    std::lock_guard<std::mutex> lk(gActiveSettingsMu);
    gActiveSettings = s;
    gActiveSettingsInited = true;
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

std::wstring getDefaultRecordSaveDir() {
    std::wstring exe = getCurrentExePath();
    size_t pos = exe.find_last_of(L"\\/");
    std::wstring exeDir = (pos != std::wstring::npos) ? exe.substr(0, pos) : L".";
    std::wstring portableDir = exeDir + L"\\Recordings";

    // 轻量探测 <exeDir> 是否可写：便携目录优先用 <exeDir>\Recordings；
    // 若软件被安装到 Program Files 等只读目录，自动回退到 %USERPROFILE%\Videos\YGShot 避免导出无权限失败
    auto isDirWritable = [](const std::wstring& dir) -> bool {
        std::wstring probe = dir + L"\\.ygshot_dir_probe_" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
        HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        CloseHandle(h);
        return true;
    };
    DWORD attr = GetFileAttributesW(portableDir.c_str());
    bool portableWritable = (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
        ? isDirWritable(portableDir)
        : isDirWritable(exeDir);
    if (portableWritable) {
        return portableDir;
    }

    wchar_t prof[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::wstring(prof) + L"\\Videos\\YGShot";
    }
    return portableDir;
}

} // namespace yg
