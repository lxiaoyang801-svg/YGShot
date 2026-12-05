#pragma once
#include "common.h"

namespace yg {

struct HotkeySpec {
    UINT mods = 0; // MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN
    UINT vk   = 0;

    bool empty() const { return vk == 0; }
    bool operator==(const HotkeySpec& o) const { return mods == o.mods && vk == o.vk; }
    bool operator!=(const HotkeySpec& o) const { return !(*this == o); }
};

struct AppSettings {
    std::wstring langCode = L"auto"; // "auto" 或 "zh-CN"/"zh-TW"/"en"/"ja"/"ko"/"fr"/"de"/"es"
    bool autoSaveCollection = true;  // 截图完成后自动保存到截图收藏夹（默认开启）
    HotkeySpec hkCapture{ MOD_CONTROL, '1' };
    HotkeySpec hkCanvas{ MOD_CONTROL, '2' };
    std::vector<std::wstring> customGroups; // 收藏夹顶部自定义分组
};

// 获取同目录配置文件路径：<exeDir>\settings.ini
std::wstring getSettingsIniPath();

// 加载与保存配置（写盘至 <exeDir>\settings.ini）
AppSettings loadAppSettings();
bool saveAppSettings(const AppSettings& s);

// 当前用户开机自启动读写（HKCU\Software\Microsoft\Windows\CurrentVersion\Run -> YGShot）
bool isAutoStartEnabled();
bool setAutoStartEnabled(bool enable);

// 热键文本化 / 解析 / 合法性判定
std::wstring formatHotkey(const HotkeySpec& hk);
bool parseHotkey(const std::wstring& text, HotkeySpec& out);
bool isAcceptableHotkey(UINT mods, UINT vk);

// 默认快捷键
inline HotkeySpec defaultCaptureHotkey() { return HotkeySpec{ MOD_CONTROL, '1' }; }
inline HotkeySpec defaultCanvasHotkey()  { return HotkeySpec{ MOD_CONTROL, '2' }; }

} // namespace yg
