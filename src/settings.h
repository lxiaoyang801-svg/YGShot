#pragma once
#include "common.h"

namespace yg {

struct HotkeySpec {
    UINT mods = 0; // MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN
    UINT vk   = 0; // 第 1 非修饰键（键盘 VK 或 VK_LBUTTON / VK_RBUTTON）
    UINT vk2  = 0; // 第 2 非修饰键（可选：多键组合或单键 + 鼠标左/右键）
    UINT vk3  = 0; // 第 3 非修饰键（可选：三键组合）

    int modCount() const {
        int c = 0;
        if (mods & MOD_CONTROL) ++c;
        if (mods & MOD_ALT)     ++c;
        if (mods & MOD_SHIFT)   ++c;
        if (mods & MOD_WIN)     ++c;
        return c;
    }
    int keyCount() const {
        return (vk != 0 ? 1 : 0) + (vk2 != 0 ? 1 : 0) + (vk3 != 0 ? 1 : 0);
    }
    int totalCount() const { return modCount() + keyCount(); }
    bool empty() const { return mods == 0 && vk == 0 && vk2 == 0 && vk3 == 0; }
    UINT mouseVk() const {
        if (vk == VK_LBUTTON || vk == VK_RBUTTON) return vk;
        if (vk2 == VK_LBUTTON || vk2 == VK_RBUTTON) return vk2;
        if (vk3 == VK_LBUTTON || vk3 == VK_RBUTTON) return vk3;
        return 0;
    }
    bool hasMouse() const { return mouseVk() != 0; }
    // Win32 RegisterHotKey 仅原生支持“0~4 个修饰键 + 恰好 1 个键盘主键”
    bool canUseRegisterHotKey() const {
        return !empty() && keyCount() == 1 && !hasMouse();
    }
    bool operator==(const HotkeySpec& o) const {
        return mods == o.mods && vk == o.vk && vk2 == o.vk2 && vk3 == o.vk3;
    }
    bool operator!=(const HotkeySpec& o) const { return !(*this == o); }
};

struct AppSettings {
    std::wstring langCode = L"auto"; // "auto" 或 "zh-CN"/"zh-TW"/"en"/"ja"/"ko"/"fr"/"de"/"es"
    bool autoSaveCollection = true;  // 截图完成后自动保存到截图收藏夹（默认开启）
    bool smartSelection = false;     // 智能选区（窗口/UI控件层级吸附与视觉补盲，默认关闭）
    bool ocrOverlayMode = true;      // true=原图覆盖（默认，仿 Snow Shot），false=侧边面板（经典模式）
    HotkeySpec hkCapture{ MOD_CONTROL, '1', 0, 0 };
    HotkeySpec hkCanvas{ MOD_CONTROL, '2', 0, 0 };
    HotkeySpec hkCanvasPass{ 0, VK_TAB, 0, 0 }; // 演示画布开启时的鼠标穿透快捷键（默认 Tab）
    std::vector<std::wstring> customGroups; // 收藏夹顶部自定义分组
};

// 获取同目录配置文件路径：<exeDir>\settings.ini
std::wstring getSettingsIniPath();

// 加载与保存配置（写盘至 <exeDir>\settings.ini）
AppSettings loadAppSettings();
bool saveAppSettings(const AppSettings& s);

// 进程内线程安全活跃配置快照（供截图/贴图/翻译线程实时读取）
AppSettings getActiveAppSettings();
void setActiveAppSettings(const AppSettings& s);

// 当前用户开机自启动读写（HKCU\Software\Microsoft\Windows\CurrentVersion\Run -> YGShot）
bool isAutoStartEnabled();
bool setAutoStartEnabled(bool enable);

// 热键文本化 / 解析 / 规范化与合法性判定（支持单键、两键、三键及键盘 + 鼠标左/右键）
UINT modBitFromVk(UINT vk);
bool isMouseHotkeyVk(UINT vk);
bool isSupportedHotkeyVk(UINT vk);
bool normalizeHotkey(HotkeySpec& hk);
std::wstring formatHotkey(const HotkeySpec& hk);    // 界面本地化展示
std::wstring formatHotkeyIni(const HotkeySpec& hk); // INI 稳定英文存储
bool parseHotkey(const std::wstring& text, HotkeySpec& out);

// 默认快捷键
inline HotkeySpec defaultCaptureHotkey()    { return HotkeySpec{ MOD_CONTROL, '1', 0, 0 }; }
inline HotkeySpec defaultCanvasHotkey()     { return HotkeySpec{ MOD_CONTROL, '2', 0, 0 }; }
inline HotkeySpec defaultCanvasPassHotkey() { return HotkeySpec{ 0, VK_TAB, 0, 0 }; }

// 轻量低级键鼠钩子热键匹配器（用于 RegisterHotKey 不支持的纯修饰键、多非修饰键及鼠标左/右键组合）
struct HotkeyHookMatcher {
    UINT downMods = 0;
    bool downKeys[256]{};
    UINT peakMods = 0;
    bool otherKeyDuringMod = false;
    bool suppressNextLUp = false;
    bool suppressNextRUp = false;
    uint32_t firedMask = 0;

    void reset() {
        downMods = currentAsyncMods();
        for (int k = 1; k < 256; ++k) {
            downKeys[k] = (modBitFromVk(static_cast<UINT>(k)) == 0 && !isMouseHotkeyVk(static_cast<UINT>(k)) &&
                           (GetAsyncKeyState(k) & 0x8000) != 0);
        }
        downKeys[0] = false;
        peakMods = 0;
        otherKeyDuringMod = (downMods != 0);
        suppressNextLUp = false;
        suppressNextRUp = false;
        firedMask = 0;
    }

    static UINT currentAsyncMods() {
        UINT m = 0;
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) m |= MOD_CONTROL;
        if (GetAsyncKeyState(VK_MENU) & 0x8000)    m |= MOD_ALT;
        if (GetAsyncKeyState(VK_SHIFT) & 0x8000)   m |= MOD_SHIFT;
        if ((GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)) m |= MOD_WIN;
        return m;
    }

    // 处理 WH_KEYBOARD_LL 事件，返回命中的热键下标（-1 表示未命中），outBlock 表示是否拦截本次键盘事件
    int onKeyEvent(WPARAM wp, UINT vk, const HotkeySpec* specs, int count, bool& outBlock) {
        outBlock = false;
        const bool isDown = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
        const bool isUp   = (wp == WM_KEYUP   || wp == WM_SYSKEYUP);
        if (!isDown && !isUp) return -1;

        const UINT mb = modBitFromVk(vk);
        if (isDown) {
            if (mb != 0) {
                if ((downMods & mb) == 0) {
                    downMods |= mb;
                    peakMods |= mb;
                }
                return -1;
            }
            otherKeyDuringMod = true;
            if (vk >= 256) return -1;
            const bool isRepeat = downKeys[vk];
            downKeys[vk] = true;
            if (isRepeat) {
                // 按住不放期间，若该键已触发某组合则继续吞掉 repeat 避免打字泄露
                for (int i = 0; i < count; ++i) {
                    if ((firedMask & (1u << i)) && (specs[i].vk == vk || specs[i].vk2 == vk || specs[i].vk3 == vk)) {
                        outBlock = true;
                        break;
                    }
                }
                return -1;
            }
            const UINT curMods = currentAsyncMods() | downMods;
            for (int i = 0; i < count; ++i) {
                const auto& hk = specs[i];
                if (hk.empty() || hk.canUseRegisterHotKey() || hk.hasMouse() || hk.keyCount() == 0) continue;
                if (curMods != hk.mods) continue;
                bool vkInSpec = false;
                bool allDown = true;
                for (UINT k : { hk.vk, hk.vk2, hk.vk3 }) {
                    if (k == 0) continue;
                    if (k == vk) {
                        vkInSpec = true;
                    } else if (k >= 256 || !downKeys[k] || (GetAsyncKeyState(static_cast<int>(k)) & 0x8000) == 0) {
                        allDown = false;
                        break;
                    }
                }
                if (vkInSpec && allDown) {
                    if ((firedMask & (1u << i)) == 0) {
                        firedMask |= (1u << i);
                        outBlock = true;
                        return i;
                    }
                }
            }
            return -1;
        }

        // KEYUP（永不拦截，防止系统卡键）
        if (mb != 0) {
            int triggered = -1;
            if (!otherKeyDuringMod && peakMods != 0) {
                for (int i = 0; i < count; ++i) {
                    const auto& hk = specs[i];
                    if (hk.empty() || hk.keyCount() != 0) continue;
                    if (hk.mods == peakMods) {
                        triggered = i;
                        otherKeyDuringMod = true; // 防止松开第 2/3 个修饰键时二次触发
                        break;
                    }
                }
            }
            // 仅当左右同类修饰键均已松开时才清除对应修饰位
            if ((currentAsyncMods() & mb) == 0) {
                downMods &= ~mb;
            }
            if (downMods == 0) {
                peakMods = 0;
                otherKeyDuringMod = false;
            }
            for (int i = 0; i < count; ++i) {
                if (specs[i].mods & mb) firedMask &= ~(1u << i);
            }
            return triggered;
        }
        if (vk < 256) {
            downKeys[vk] = false;
            for (int i = 0; i < count; ++i) {
                if (specs[i].vk == vk || specs[i].vk2 == vk || specs[i].vk3 == vk) {
                    firedMask &= ~(1u << i);
                }
            }
        }
        return -1;
    }

    // 处理 WH_MOUSE_LL 事件，返回命中的热键下标（-1 表示未命中），outBlock 表示是否拦截本次鼠标事件
    int onMouseEvent(WPARAM wp, const HotkeySpec* specs, int count, bool& outBlock) {
        outBlock = false;
        if (wp == WM_LBUTTONUP && suppressNextLUp) {
            suppressNextLUp = false;
            outBlock = true;
            return -1;
        }
        if (wp == WM_RBUTTONUP && suppressNextRUp) {
            suppressNextRUp = false;
            outBlock = true;
            return -1;
        }
        UINT mvk = 0;
        if (wp == WM_LBUTTONDOWN) mvk = VK_LBUTTON;
        else if (wp == WM_RBUTTONDOWN) mvk = VK_RBUTTON;
        else return -1;

        otherKeyDuringMod = true;
        const UINT curMods = currentAsyncMods();
        for (int i = 0; i < count; ++i) {
            const auto& hk = specs[i];
            if (hk.empty() || hk.mouseVk() != mvk) continue;
            if (curMods != hk.mods) continue;
            bool allKbDown = true;
            for (UINT k : { hk.vk, hk.vk2, hk.vk3 }) {
                if (k == 0 || k == mvk) continue;
                if ((GetAsyncKeyState(static_cast<int>(k)) & 0x8000) == 0) {
                    allKbDown = false;
                    break;
                }
            }
            if (allKbDown) {
                if (mvk == VK_LBUTTON) suppressNextLUp = true;
                else                   suppressNextRUp = true;
                outBlock = true;
                return i;
            }
        }
        return -1;
    }
};

} // namespace yg
