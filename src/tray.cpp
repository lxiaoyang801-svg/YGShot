#include "tray.h"
#include "lang.h"

namespace yg {

TrayManager::~TrayManager() {
    shutdown();
}

HICON TrayManager::createAppIcon() {
    int cx = GetSystemMetrics(SM_CXSMICON);
    int cy = GetSystemMetrics(SM_CYSMICON);
    if (HICON resIcon = static_cast<HICON>(LoadImageW(
            GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP_ICON),
            IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR))) {
        return resIcon;
    }

    constexpr int S = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = S;
    bi.bV5Height = -S;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !bits) return LoadIconW(nullptr, IDI_APPLICATION);

    auto* px = static_cast<uint32_t*>(bits);
    auto setPx = [&](int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x >= 0 && x < S && y >= 0 && y < S) {
            px[y * S + x] = (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
        }
    };

    // 绘制圆角蓝青渐变底 + 白色四角取景框（简洁锐利）
    for (int y = 0; y < S; ++y) {
        for (int x = 0; x < S; ++x) {
            float dx = std::max(0.0f, std::abs(x - 15.5f) - 9.5f);
            float dy = std::max(0.0f, std::abs(y - 15.5f) - 9.5f);
            float dist = std::sqrt(dx * dx + dy * dy);
            if (dist <= 6.0f) {
                float alpha = std::clamp(6.0f - dist + 0.5f, 0.0f, 1.0f);
                float t = static_cast<float>(x + y) / (2.0f * (S - 1));
                uint8_t r = static_cast<uint8_t>(22 + t * 14);
                uint8_t g = static_cast<uint8_t>(119 + t * 75);
                uint8_t b = static_cast<uint8_t>(255 - t * 25);
                setPx(x, y, r, g, b, static_cast<uint8_t>(alpha * 255));
            } else {
                setPx(x, y, 0, 0, 0, 0);
            }
        }
    }

    // 白色取景框四角 + 中心小点
    auto fillWhite = [&](int x0, int y0, int x1, int y1) {
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x)
                setPx(x, y, 255, 255, 255, 255);
    };
    // 左上
    fillWhite(7, 7, 13, 9);   fillWhite(7, 7, 9, 13);
    // 右上
    fillWhite(18, 7, 24, 9);  fillWhite(22, 7, 24, 13);
    // 左下
    fillWhite(7, 22, 13, 24); fillWhite(7, 18, 9, 24);
    // 右下
    fillWhite(18, 22, 24, 24); fillWhite(22, 18, 24, 24);
    // 中心取景点
    fillWhite(14, 14, 17, 17);

    HBITMAP hMask = CreateBitmap(S, S, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = hColor;
    ii.hbmMask = hMask;
    HICON hIcon = CreateIconIndirect(&ii);
    DeleteObject(hColor);
    DeleteObject(hMask);
    return hIcon ? hIcon : LoadIconW(nullptr, IDI_APPLICATION);
}

bool TrayManager::init(HWND msgHwnd) {
    hwnd_ = msgHwnd;
    if (!icon_) icon_ = createAppIcon();
    if (lastTip_.empty()) lastTip_ = tr(StrId::AppName);
    return readd();
}

bool TrayManager::readd() {
    if (!hwnd_) return false;
    if (!icon_) icon_ = createAppIcon();

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY_ICON;
    nid.hIcon = icon_;
    const wchar_t* tip = lastTip_.empty() ? tr(StrId::AppName) : lastTip_.c_str();
    lstrcpynW(nid.szTip, tip, ARRAYSIZE(nid.szTip));

    // 若系统连续广播两次 TaskbarCreated，图标已存在时 NIM_ADD 会返回 FALSE，此时以 NIM_MODIFY 兜底确认
    bool ok = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (!ok) {
        ok = Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE;
    }
    added_ = ok;
    return added_;
}

void TrayManager::updateTip(const std::wstring& capHk, const std::wstring& canHk, const std::wstring& recHk) {
    wchar_t buf[128]{};
    const wchar_t* s1 = capHk.empty() ? L"-" : capHk.c_str();
    const wchar_t* s2 = canHk.empty() ? L"-" : canHk.c_str();
    const wchar_t* s3 = recHk.empty() ? L"-" : recHk.c_str();
    swprintf_s(buf, tr(StrId::TrayTipFmt), s1, s2, s3);
    lastTip_ = buf;

    if (!added_ || !hwnd_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    nid.uFlags = NIF_TIP;
    lstrcpynW(nid.szTip, lastTip_.c_str(), ARRAYSIZE(nid.szTip));
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayManager::shutdown() {
    if (added_ && hwnd_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        added_ = false;
    }
    if (icon_) {
        DestroyIcon(icon_);
        icon_ = nullptr;
    }
}

void TrayManager::showBalloon(const wchar_t* title, const wchar_t* body) {
    if (!added_ || !hwnd_) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
    lstrcpynW(nid.szInfoTitle, title, ARRAYSIZE(nid.szInfoTitle));
    lstrcpynW(nid.szInfo, body, ARRAYSIZE(nid.szInfo));
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayManager::showContextMenu(HWND msgHwnd, bool hasPins, bool pinsHidden, bool hasClickThrough,
                                  const std::wstring& capHk, const std::wstring& canHk, const std::wstring& recHk,
                                  const std::wstring& pinClipHk, const std::wstring& colHk) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    std::wstring capLbl = tr(StrId::TrayCapture);
    if (!capHk.empty()) capLbl += L"\t" + capHk;
    std::wstring canLbl = tr(StrId::TrayCanvas);
    if (!canHk.empty()) canLbl += L"\t" + canHk;
    std::wstring recLbl = tr(StrId::TrayRecord);
    if (!recHk.empty()) recLbl += L"\t" + recHk;
    std::wstring pinClipLbl = tr(StrId::TrayPinClipboard);
    if (!pinClipHk.empty()) pinClipLbl += L"\t" + pinClipHk;
    std::wstring colLbl = tr(StrId::TrayCollection);
    if (!colHk.empty()) colLbl += L"\t" + colHk;

    AppendMenuW(menu, MF_STRING, IDM_TRAY_CAPTURE, capLbl.c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_PRESENTER, canLbl.c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_RECORD, recLbl.c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_PIN_CLIPBOARD, pinClipLbl.c_str());
    AppendMenuW(menu, MF_STRING, IDM_TRAY_HISTORY, colLbl.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    UINT toggleFlags = MF_STRING | (hasPins ? 0 : MF_GRAYED);
    AppendMenuW(menu, toggleFlags, IDM_TRAY_TOGGLE_PINS,
                pinsHidden ? tr(StrId::TrayShowPins) : tr(StrId::TrayHidePins));
    if (hasClickThrough) {
        AppendMenuW(menu, MF_STRING, IDM_TRAY_UNTHROUGH_PINS, tr(StrId::TrayUnthroughPins));
    }
    AppendMenuW(menu, toggleFlags, IDM_TRAY_CLOSE_ALL_PINS, tr(StrId::TrayCloseAllPins));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING, IDM_TRAY_RECORD_DIR, tr(StrId::TrayRecordDir));
    AppendMenuW(menu, MF_STRING, IDM_TRAY_SETTINGS, tr(StrId::TraySettings));
    AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, tr(StrId::TrayExit));

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(msgHwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, msgHwnd, nullptr);
    PostMessageW(msgHwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

} // namespace yg
