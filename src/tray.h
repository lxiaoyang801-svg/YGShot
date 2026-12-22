#pragma once
#include "common.h"

namespace yg {

enum : UINT {
    IDM_TRAY_CAPTURE          = 2001,
    IDM_TRAY_PRESENTER        = 2007,
    IDM_TRAY_RECORD           = 2010,
    IDM_TRAY_PIN_CLIPBOARD    = 2002,
    IDM_TRAY_HISTORY          = 2006,
    IDM_TRAY_TOGGLE_PINS      = 2003,
    IDM_TRAY_UNTHROUGH_PINS   = 2004,
    IDM_TRAY_CLOSE_ALL_PINS   = 2005,
    IDM_TRAY_SETTINGS         = 2008,
    IDM_TRAY_EXIT             = 2009,
    IDM_TRAY_RECORD_DIR       = 2011,
};

class TrayManager {
public:
    ~TrayManager();

    bool init(HWND msgHwnd);
    bool readd();
    void shutdown();
    void updateTip(const std::wstring& capHk, const std::wstring& canHk, const std::wstring& recHk);
    void showBalloon(const wchar_t* title, const wchar_t* body);
    void showContextMenu(HWND msgHwnd, bool hasPins, bool pinsHidden, bool hasClickThrough,
                         const std::wstring& capHk, const std::wstring& canHk, const std::wstring& recHk,
                         const std::wstring& pinClipHk = {}, const std::wstring& colHk = {});
    HICON icon() const { return icon_; }

private:
    HICON createAppIcon();

    HWND hwnd_ = nullptr;
    HICON icon_ = nullptr;
    std::wstring lastTip_;
    bool added_ = false;
};

} // namespace yg
