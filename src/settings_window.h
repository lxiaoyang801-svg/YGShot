#pragma once
#include "common.h"
#include "settings.h"

namespace yg {

enum class SettingsPage : int {
    General = 0,
    Hotkeys = 1,
    Translate = 2,
    Collection = 3,
    About = 4,
};

struct SettingsWindowCallbacks {
    // 配置变更（语言或快捷键）后立即生效：返回全局热键的实时注册状态（true=已生效/未设置，false=冲突）
    std::function<void(const AppSettings& s, bool& outCapOk, bool& outCanOk, bool& outRecOk,
                       bool& outPinClipOk, bool& outColOk)> onApplySettings;
    // 录制快捷键期间临时暂停/恢复全局热键
    std::function<void(bool suspend)> onSuspendHotkeys;
    // 收藏夹卡片点击「贴图」
    std::function<void(const ImageBuffer& img, POINT screenPos)> onPin;
    // 托盘轻提示通知
    std::function<void(const wchar_t* title, const wchar_t* body)> onNotify;
    // 设置中心窗口销毁关闭后回调（供主程序安排空闲内存回收）
    std::function<void()> onClosed;
};

// 打开或前置设置中心窗口并切换到指定页面
void showSettingsWindow(HINSTANCE hInst, HWND owner, SettingsPage initialPage,
                        const AppSettings& currentSettings, bool capHkOk, bool canHkOk, bool recHkOk,
                        bool pinClipHkOk, bool colHkOk,
                        SettingsWindowCallbacks cb);

// 查询设置中心窗口当前是否处于打开状态
bool isSettingsWindowOpen();

// 若设置中心已打开且正在显示收藏夹，刷新列表
void refreshSettingsCollectionIfOpen();

// 关闭设置中心窗口（程序退出时调用）
void closeSettingsWindow();

} // namespace yg
