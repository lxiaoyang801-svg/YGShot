#include "ocr_panel.h"
#include "capture.h"
#include "lang.h"

namespace yg {

namespace {

constexpr wchar_t kPanelClass[] = L"YGShot_OcrPanel";
enum : UINT {
    IDC_OCR_EDIT      = 4001,
    IDC_OCR_COPY      = 4002,
    IDC_OCR_TABLE     = 4003,
    IDC_OCR_MD        = 4004,
    IDC_OCR_BILINGUAL = 4005,
};

struct PanelState {
    HWND hwnd = nullptr;
    HWND owner = nullptr;
    HWND edit = nullptr;
    WNDPROC origEditProc = nullptr;
    HWND btnCopy = nullptr;
    HWND btnTable = nullptr;
    HWND btnMd = nullptr;
    HWND btnBilingual = nullptr;
    HFONT font = nullptr;
    HBRUSH whiteBrush = nullptr;

    RECT anchorRect{};
    bool placed = false;
    ULONGLONG lastResizeMs = 0;
    int wantW = 0;     // 期望宽度（表格按列宽撑大，普通文本保持紧凑）
    int tablePx = 0;   // 表格所有列合计像素宽

    std::wstring plainText;
    std::wstring bilingualText;
    std::wstring tabText;
    std::wstring mdText;
    std::wstring statusText;
    bool hasTable = false;
    bool asTable = false;
    bool asMd = false;
    bool isTranslateMode = false;
    bool asBilingual = false;
    bool autoCloseOnBlur = false;
    bool loading = false;
    std::function<void()> onCopied;
    float dpi = 1.0f;
};

PanelState* gPanel = nullptr;
bool gLastMdPref = false;
bool gLastBilingualPref = false;

inline int px(const PanelState* st, float v) {
    return static_cast<int>(std::lround(v * (st ? st->dpi : 1.0f)));
}

// 将 Tab 分隔表格转为标准 Markdown 表格（参考 MrTangLuyao/sniplite/src/ocr_ui.c）
std::wstring buildMarkdownTable(const std::wstring& tab) {
    if (tab.empty()) return {};
    int ncol = 1, col = 1;
    for (wchar_t c : tab) {
        if (c == L'\t') {
            ++col;
        } else if (c == L'\n') {
            ncol = std::max(ncol, col);
            col = 1;
        }
    }
    ncol = std::max(ncol, col);

    std::wstring md;
    const size_t n = tab.size();
    size_t p = 0;
    for (int row = 0; p < n; ++row) {
        md += L"|";
        for (int c = 0; c < ncol; ++c) {
            md += L" ";
            for (; p < n && tab[p] != L'\t' && tab[p] != L'\r' && tab[p] != L'\n'; ++p) {
                if (tab[p] == L'|') md += L"\\";
                md.push_back(tab[p]);
            }
            md += L" |";
            if (p < n && tab[p] == L'\t') ++p;
        }
        while (p < n && (tab[p] == L'\r' || tab[p] == L'\n')) ++p;
        if (row == 0) {
            md += L"\r\n|";
            for (int c = 0; c < ncol; ++c) md += L" --- |";
        }
        if (p < n) md += L"\r\n";
    }
    return md;
}

void applyTableTabStops(PanelState* st) {
    if (!st || !st->edit || st->tabText.empty()) {
        if (st) st->tablePx = 0;
        return;
    }
    constexpr int kMaxCols = 64;
    int wide[kMaxCols]{};
    int ncol = 0;

    HDC dc = GetDC(st->edit);
    if (!dc) return;
    HGDIOBJ old = SelectObject(dc, st->font);
    TEXTMETRICW tm{};
    SIZE letters{};
    GetTextMetricsW(dc, &tm);
    GetTextExtentPoint32W(dc, L"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz", 52, &letters);

    const wchar_t* p = st->tabText.data();
    const wchar_t* end = p + st->tabText.size();
    while (p < end) {
        int col = 0;
        for (;; ++col) {
            const wchar_t* q = p;
            while (q < end && *q != L'\t' && *q != L'\r' && *q != L'\n') ++q;
            SIZE sz{};
            if (col < kMaxCols && q > p && GetTextExtentPoint32W(dc, p, static_cast<int>(q - p), &sz)) {
                wide[col] = std::max<int>(wide[col], sz.cx);
            }
            p = q;
            if (p >= end || *p != L'\t') break;
            ++p;
        }
        ncol = std::max(ncol, std::min(col + 1, kMaxCols));
        while (p < end && (*p == L'\r' || *p == L'\n')) ++p;
    }
    SelectObject(dc, old);
    ReleaseDC(st->edit, dc);

    int unit = std::max<int>(tm.tmAveCharWidth, 1);
    if (letters.cx > 0) unit = (letters.cx / 26 + 1) / 2;

    UINT stops[kMaxCols]{};
    int at = 0;
    for (int c = 0; c < ncol; ++c) {
        at += wide[c] + px(st, 16.0f);
        stops[c] = static_cast<UINT>((at * 4 + unit - 1) / unit);
    }
    st->tablePx = at;
    SendMessageW(st->edit, EM_SETTABSTOPS, static_cast<WPARAM>(ncol), reinterpret_cast<LPARAM>(stops));
}

void layoutPanel(PanelState* st) {
    if (!st || !st->hwnd) return;
    RECT rc{};
    GetClientRect(st->hwnd, &rc);
    int w = rectW(rc), h = rectH(rc);
    int barH = px(st, 44.0f);
    int padX = px(st, 10.0f);
    int padTop = px(st, 8.0f);
    int bh = px(st, 28.0f);
    int by = h - barH + (barH - bh) / 2;
    int gap = px(st, 8.0f);

    int copyW = px(st, 74.0f);
    int tblW  = px(st, 62.0f);
    int mdW   = px(st, 88.0f);
    int biW   = px(st, 78.0f);

    HDWP hdwp = BeginDeferWindowPos(5);
    auto placeChild = [&](HWND child, int x, int y, int cw, int ch) {
        if (!child) return;
        const UINT fl = SWP_NOZORDER | SWP_NOACTIVATE;
        if (hdwp) {
            hdwp = DeferWindowPos(hdwp, child, nullptr, x, y, cw, ch, fl);
        } else {
            SetWindowPos(child, nullptr, x, y, cw, ch, fl);
        }
    };

    placeChild(st->edit, padX, padTop, std::max(100, w - padX - 2), std::max(60, h - barH - padTop - 2));

    int rx = w - padX;
    rx -= copyW;
    placeChild(st->btnCopy, rx, by, copyW, bh);
    if (st->btnBilingual && IsWindowVisible(st->btnBilingual)) {
        rx -= gap + biW;
        placeChild(st->btnBilingual, rx, by, biW, bh);
    }
    if (st->btnTable && IsWindowVisible(st->btnTable)) {
        rx -= gap + tblW;
        placeChild(st->btnTable, rx, by, tblW, bh);
    }
    if (st->btnMd && IsWindowVisible(st->btnMd)) {
        rx -= gap + mdW;
        placeChild(st->btnMd, rx, by, mdW, bh);
    }
    if (hdwp) EndDeferWindowPos(hdwp);
}

// 参照 MrTangLuyao/sniplite/src/ocr_ui.c panel_move()：
// 贴在选区右侧（放不下换左侧，再放不下靠屏右缘），高度精准跟随选区高度，表格按列宽自动展宽
// 性能优化：仅平移时走 SWP_NOSIZE|SWP_NOZORDER 零重排零重绘；实时缩放时对尺寸重排节流，松手瞬间精准对齐
void panelMove(PanelState* st, bool activate, bool liveDrag = false) {
    if (!st || !st->hwnd) return;
    const RECT& sel = st->anchorRect;
    MONITORINFO mi{ sizeof(mi) };
    HMONITOR hmon = MonitorFromRect(&sel, MONITOR_DEFAULTTONEAREST);
    if (!hmon || !GetMonitorInfoW(hmon, &mi)) {
        mi.rcMonitor = RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    }
    const RECT& mon = mi.rcMonitor;
    const int monW = std::max<int>(320, mon.right - mon.left);
    const int monH = std::max<int>(240, mon.bottom - mon.top);

    const int gap   = px(st, 8.0f);
    const int least = px(st, 340.0f);
    int pw = std::max(st->wantW, least);
    int x = 0;

    int rightSpace = mon.right - gap - (sel.right + gap);
    int leftSpace  = sel.left - gap - (mon.left + gap);
    if (rightSpace >= least) {
        pw = std::min(pw, rightSpace);
        x = sel.right + gap;
    } else if (leftSpace >= least) {
        pw = std::min(pw, leftSpace);
        x = sel.left - gap - pw;
    } else {
        pw = std::min(least, std::max(px(st, 260.0f), monW - 2 * gap));
        x = mon.right - gap - pw;
    }

    const int minH = px(st, 220.0f);
    const int maxH = std::max(minH, monH - 2 * gap);
    int ph = std::clamp(rectH(sel), minH, maxH);
    ph = std::min(ph, std::max(180, monH - 2 * gap));
    int y = std::clamp<int>(sel.top, mon.top + gap, std::max<int>(mon.top + gap, mon.bottom - gap - ph));

    RECT curRc{};
    GetWindowRect(st->hwnd, &curRc);
    const int oldW = rectW(curRc);
    const int oldH = rectH(curRc);
    const bool sizeChanged = (!st->placed || pw != oldW || ph != oldH);
    const bool posChanged  = (!st->placed || x != curRc.left || y != curRc.top);

    if (st->placed && !sizeChanged && !posChanged) {
        if (!liveDrag) {
            InvalidateRect(st->hwnd, nullptr, FALSE);
        }
        return;
    }

    // 实时拖拽缩放期间：若尺寸改变但距上次尺寸重排不足 32ms，先仅实时平移位置（保持原尺寸零重排），避免高频重排 EDIT 卡顿
    if (liveDrag && st->placed && sizeChanged) {
        ULONGLONG nowMs = GetTickCount64();
        if (nowMs - st->lastResizeMs < 32) {
            if (posChanged) {
                SetWindowPos(st->hwnd, nullptr, x, y, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return;
        }
        st->lastResizeMs = nowMs;
    }

    if (st->placed && !sizeChanged) {
        // 纯平移快速路径：不改 Z-Order、不改尺寸、不触发 WM_SIZE/layoutPanel/EDIT 重排，DWM GPU 直接平移
        SetWindowPos(st->hwnd, nullptr, x, y, 0, 0,
                     SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (!liveDrag) {
            InvalidateRect(st->hwnd, nullptr, FALSE);
        }
        return;
    }

    UINT flags = SWP_SHOWWINDOW | (activate ? 0 : SWP_NOACTIVATE);
    if (st->placed) flags |= SWP_NOZORDER;
    const bool willTriggerWmSize = (oldW != pw || oldH != ph);

    SetWindowPos(st->hwnd, st->placed ? nullptr : HWND_TOPMOST, x, y, pw, ph, flags);
    st->placed = true;
    // SetWindowPos 尺寸改变时已同步触发 WM_SIZE -> layoutPanel + InvalidateRect，仅在尺寸恰巧未变时补一次布局与刷新
    if (!willTriggerWmSize) {
        layoutPanel(st);
        InvalidateRect(st->hwnd, nullptr, FALSE);
    }
}

LRESULT CALLBACK editEscSubProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (st && msg == WM_KEYDOWN) {
        if (wp == VK_ESCAPE) {
            HWND owner = st->owner;
            DestroyWindow(st->hwnd);
            if (owner && IsWindow(owner)) SetForegroundWindow(owner);
            return 0;
        }
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            if (wp == 'A') {
                SendMessageW(hwnd, EM_SETSEL, 0, -1);
                return 0;
            }
            if (wp == VK_RETURN) {
                PostMessageW(st->hwnd, WM_COMMAND, MAKEWPARAM(IDC_OCR_COPY, BN_CLICKED),
                             reinterpret_cast<LPARAM>(st->btnCopy));
                return 0;
            }
        }
    }
    if (st && msg == WM_CHAR && (wp == 0x01 || wp == 0x0A)) {
        return 0; // 吞掉 Ctrl+A / Ctrl+Enter 产生的控制字符提示音
    }
    WNDPROC orig = st ? st->origEditProc : nullptr;
    return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

void rebuildEditControl(PanelState* st, const wchar_t* overrideText = nullptr) {
    if (!st || !st->hwnd) return;
    bool hadFocus = (st->edit && GetFocus() == st->edit);
    if (st->edit) {
        if (st->origEditProc) {
            SetWindowLongPtrW(st->edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(st->origEditProc));
            st->origEditProc = nullptr;
        }
        DestroyWindow(st->edit);
        st->edit = nullptr;
    }

    DWORD style = WS_CHILD | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL;
    if (st->asTable) {
        style |= WS_HSCROLL | ES_AUTOHSCROLL;
    }

    st->edit = CreateWindowExW(
        0, L"EDIT", nullptr, style,
        0, 0, 100, 100, st->hwnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_EDIT)),
        GetModuleHandleW(nullptr), nullptr);
    if (!st->edit) return;

    SetWindowLongPtrW(st->edit, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    st->origEditProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(st->edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(editEscSubProc)));

    SendMessageW(st->edit, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), FALSE);
    SendMessageW(st->edit, EM_SETLIMITTEXT, 0, 0);
    if (st->asTable) {
        applyTableTabStops(st);
    } else {
        st->tablePx = 0;
    }

    if (overrideText) {
        SetWindowTextW(st->edit, overrideText);
    } else {
        const std::wstring& content = st->asTable
            ? (st->asMd ? st->mdText : st->tabText)
            : ((st->isTranslateMode && st->asBilingual) ? st->bilingualText : st->plainText);
        SetWindowTextW(st->edit, content.c_str());
    }
    layoutPanel(st);
    SetWindowPos(st->edit, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (hadFocus) SetFocus(st->edit);
}

void paintPanel(PanelState* st, HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    int barH = px(st, 44.0f);
    RECT topArea = rc;
    topArea.bottom = std::max<LONG>(0, rc.bottom - barH);
    RECT bar = rc;
    bar.top = topArea.bottom;

    FillRect(dc, &topArea, st->whiteBrush);
    HBRUSH barBg = CreateSolidBrush(RGB(243, 244, 246));
    HBRUSH lineBr = CreateSolidBrush(RGB(218, 222, 228));
    FillRect(dc, &bar, barBg);
    RECT sep = bar;
    sep.bottom = sep.top + 1;
    FillRect(dc, &sep, lineBr);
    FrameRect(dc, &rc, lineBr);
    DeleteObject(barBg);
    DeleteObject(lineBr);

    if (!st->statusText.empty()) {
        HGDIOBJ old = SelectObject(dc, st->font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(110, 118, 129));
        int rightReserve = px(st, 10.0f) + px(st, 74.0f) + px(st, 12.0f);
        if (st->btnBilingual && IsWindowVisible(st->btnBilingual)) rightReserve += px(st, 78.0f) + px(st, 8.0f);
        if (st->btnTable && IsWindowVisible(st->btnTable)) rightReserve += px(st, 62.0f) + px(st, 8.0f);
        if (st->btnMd && IsWindowVisible(st->btnMd)) rightReserve += px(st, 88.0f) + px(st, 8.0f);
        RECT tr{ px(st, 12.0f), bar.top, std::max<LONG>(px(st, 12.0f), rc.right - rightReserve), bar.bottom };
        DrawTextW(dc, st->statusText.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, old);
    }
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK panelWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    PanelState* st = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        st = static_cast<PanelState*>(cs->lpCreateParams);
        if (st) st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
    } else {
        st = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        if (st) {
            paintPanel(st, hwnd);
            return 0;
        }
        break;

    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
        if (st && st->whiteBrush) {
            SetBkColor(reinterpret_cast<HDC>(wp), RGB(255, 255, 255));
            return reinterpret_cast<LRESULT>(st->whiteBrush);
        }
        break;

    case WM_NCHITTEST: {
        // 无标题栏设计：底部工具栏空白区域可直接按住拖动面板（参考 sniplite）
        if (!st) break;
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &p);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        if (p.y >= rc.bottom - px(st, 44.0f)) return HTCAPTION;
        return HTCLIENT;
    }

    case WM_ACTIVATE:
        if (st && st->autoCloseOnBlur && LOWORD(wp) == WA_INACTIVE) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;

    case WM_SIZE:
        layoutPanel(st);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_COMMAND:
        if (!st) break;
        switch (LOWORD(wp)) {
        case IDC_OCR_COPY: {
            if (!st->btnCopy || !IsWindowEnabled(st->btnCopy)) return 0;
            int len = st->edit ? GetWindowTextLengthW(st->edit) : 0;
            if (len > 0) {
                std::wstring txt(static_cast<size_t>(len) + 1, L'\0');
                GetWindowTextW(st->edit, txt.data(), len + 1);
                txt.resize(static_cast<size_t>(len));
                copyTextToClipboard(hwnd, txt);
            }
            auto doneCb = std::move(st->onCopied);
            DestroyWindow(hwnd);
            if (doneCb) doneCb();
            return 0;
        }
        case IDC_OCR_TABLE:
        case IDC_OCR_MD:
        case IDC_OCR_BILINGUAL: {
            const UINT cmd = LOWORD(wp);
            if (cmd == IDC_OCR_BILINGUAL) {
                st->asBilingual = (SendMessageW(st->btnBilingual, BM_GETCHECK, 0, 0) == BST_CHECKED);
                gLastBilingualPref = st->asBilingual;
                if (st->asBilingual && st->asTable) {
                    st->asTable = false;
                    SendMessageW(st->btnTable, BM_SETCHECK, BST_UNCHECKED, 0);
                    ShowWindow(st->btnMd, SW_HIDE);
                }
            } else {
                st->asTable = (SendMessageW(st->btnTable, BM_GETCHECK, 0, 0) == BST_CHECKED);
                st->asMd    = (SendMessageW(st->btnMd, BM_GETCHECK, 0, 0) == BST_CHECKED);
                gLastMdPref = st->asMd;
                if (st->asTable && st->isTranslateMode && st->asBilingual) {
                    st->asBilingual = false;
                    gLastBilingualPref = false;
                    if (st->btnBilingual) SendMessageW(st->btnBilingual, BM_SETCHECK, BST_UNCHECKED, 0);
                }
                ShowWindow(st->btnMd, st->asTable ? SW_SHOW : SW_HIDE);
                if (st->asTable && st->asMd && st->mdText.empty()) {
                    st->mdText = buildMarkdownTable(st->tabText);
                }
            }
            rebuildEditControl(st);
            int baseW = st->isTranslateMode ? px(st, 440.0f) : 0;
            int minBarW = (st->isTranslateMode && st->hasTable) ? px(st, 480.0f) : baseW;
            st->wantW = (st->asTable && st->tablePx > 0)
                ? std::max(minBarW, std::min(st->tablePx + px(st, 10.0f) + GetSystemMetrics(SM_CXVSCROLL) + px(st, 16.0f), px(st, 720.0f)))
                : minBarW;
            panelMove(st, false);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        }
        break;

    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            HWND owner = st ? st->owner : nullptr;
            DestroyWindow(hwnd);
            if (owner && IsWindow(owner)) SetForegroundWindow(owner);
            return 0;
        }
        break;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (st) {
            if (st->edit && st->origEditProc) {
                SetWindowLongPtrW(st->edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(st->origEditProc));
                st->origEditProc = nullptr;
            }
            if (st->font) DeleteObject(st->font);
            if (st->whiteBrush) DeleteObject(st->whiteBrush);
            if (gPanel == st) gPanel = nullptr;
            delete st;
        }
        trimWorkingSet();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// 复用已有面板（同 owner、同 DPI、同 blur 策略）避免选区拖动重识别时闪烁
PanelState* ensurePanel(HINSTANCE hInst, HWND owner, RECT anchorRectScreen,
                        bool isTranslateMode, bool autoCloseOnBlur,
                        std::function<void()> onCopied) {
    POINT mid{ (anchorRectScreen.left + anchorRectScreen.right) / 2,
               (anchorRectScreen.top + anchorRectScreen.bottom) / 2 };
    float dpi = getDpiScaleForPoint(mid);

    bool needRecreate = !gPanel || !gPanel->hwnd || !IsWindow(gPanel->hwnd) ||
                        gPanel->owner != owner ||
                        std::fabs(gPanel->dpi - dpi) > 0.01f ||
                        gPanel->autoCloseOnBlur != autoCloseOnBlur;
    if (needRecreate) {
        closeOcrResultPanel();

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DROPSHADOW;
        wc.lpfnWndProc = panelWndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPanelClass;
        RegisterClassExW(&wc);

        auto* st = new PanelState();
        st->owner = owner;
        st->dpi = dpi;
        st->anchorRect = anchorRectScreen;
        st->isTranslateMode = isTranslateMode;
        st->autoCloseOnBlur = autoCloseOnBlur;
        st->onCopied = std::move(onCopied);
        st->whiteBrush = CreateSolidBrush(RGB(255, 255, 255));

        HWND hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT,
            kPanelClass, L"",
            WS_POPUP | WS_CLIPCHILDREN,
            0, 0, px(st, 360.0f), px(st, 260.0f),
            owner, nullptr, hInst, st);
        if (!hwnd) {
            if (st->whiteBrush) DeleteObject(st->whiteBrush);
            delete st;
            return nullptr;
        }
        gPanel = st;

        int cornerPref = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd, 33, &cornerPref, sizeof(cornerPref));

        st->font = CreateFontW(-px(st, 15.0f), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");

        st->btnCopy = CreateWindowExW(
            0, L"BUTTON", tr(StrId::OcrBtnCopy),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            0, 0, 74, 28, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_COPY)), hInst, nullptr);
        st->btnBilingual = CreateWindowExW(
            0, L"BUTTON", tr(StrId::OcrBtnBilingual),
            WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX | BS_PUSHLIKE,
            0, 0, 78, 28, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_BILINGUAL)), hInst, nullptr);
        st->btnTable = CreateWindowExW(
            0, L"BUTTON", tr(StrId::OcrBtnTable),
            WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX | BS_PUSHLIKE,
            0, 0, 62, 28, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_TABLE)), hInst, nullptr);
        st->btnMd = CreateWindowExW(
            0, L"BUTTON", L"Markdown",
            WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX | BS_PUSHLIKE,
            0, 0, 88, 28, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_OCR_MD)), hInst, nullptr);

        for (HWND c : { st->btnCopy, st->btnBilingual, st->btnTable, st->btnMd }) {
            if (c) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), FALSE);
        }
        return st;
    }

    PanelState* st = gPanel;
    st->anchorRect = anchorRectScreen;
    st->onCopied = std::move(onCopied);
    if (st->btnCopy) SetWindowTextW(st->btnCopy, tr(StrId::OcrBtnCopy));
    if (st->btnBilingual) SetWindowTextW(st->btnBilingual, tr(StrId::OcrBtnBilingual));
    if (st->btnTable) SetWindowTextW(st->btnTable, tr(StrId::OcrBtnTable));
    st->isTranslateMode = isTranslateMode;
    return st;
}

RECT rectFromAnchorPoint(POINT pt) {
    float dpi = getDpiScaleForPoint(pt);
    int h = static_cast<int>(std::lround(340.0f * dpi));
    return RECT{ pt.x - 1, pt.y, pt.x, pt.y + h };
}

} // namespace

void closeOcrResultPanel() {
    if (gPanel && gPanel->hwnd) {
        DestroyWindow(gPanel->hwnd);
    }
}

bool isOcrResultPanelOpen() {
    return gPanel && gPanel->hwnd && IsWindowVisible(gPanel->hwnd);
}

bool isOcrResultPanelTranslateMode() {
    return isOcrResultPanelOpen() && gPanel->isTranslateMode;
}

void placeOcrPanelForRect(HINSTANCE hInst, HWND owner, RECT anchorRectScreen,
                          bool isTranslateMode, const wchar_t* statusHint,
                          std::function<void()> onCopied) {
    bool wasOpen = isOcrResultPanelOpen() && gPanel->isTranslateMode == isTranslateMode;
    PanelState* st = ensurePanel(hInst, owner, anchorRectScreen, isTranslateMode, false, std::move(onCopied));
    if (!st) return;

    st->loading = true;
    st->statusText = statusHint ? statusHint : tr(StrId::StatusOcrRunning);
    if (!wasOpen) {
        st->wantW = isTranslateMode ? px(st, 420.0f) : 0;
        st->plainText.clear();
        st->bilingualText.clear();
        st->tabText.clear();
        st->mdText.clear();
        st->hasTable = false;
        st->asTable = false;
        ShowWindow(st->btnBilingual, SW_HIDE);
        ShowWindow(st->btnTable, SW_HIDE);
        ShowWindow(st->btnMd, SW_HIDE);
        rebuildEditControl(st, L"");
        if (st->btnCopy) EnableWindow(st->btnCopy, FALSE);
    }
    panelMove(st, false);
    UpdateWindow(st->hwnd);
}

void repositionOcrResultPanel(RECT anchorRectScreen, bool liveDrag) {
    if (!isOcrResultPanelOpen()) return;
    gPanel->anchorRect = anchorRectScreen;
    panelMove(gPanel, false, liveDrag);
}

void showOcrResultPanel(HINSTANCE hInst, HWND owner, const OcrResult& res, RECT anchorRectScreen,
                        bool autoCloseOnBlur, std::function<void()> onCopied) {
    PanelState* st = ensurePanel(hInst, owner, anchorRectScreen, false, autoCloseOnBlur, std::move(onCopied));
    if (!st) return;

    st->loading = false;
    st->plainText = res.plainText;
    st->bilingualText.clear();
    st->tabText = res.tableText;
    st->mdText.clear();
    st->hasTable = res.ok && res.isTable && !res.tableText.empty();
    st->asTable = st->hasTable;
    st->asMd = st->hasTable ? gLastMdPref : false;
    st->asBilingual = false;
    ShowWindow(st->btnBilingual, SW_HIDE);

    if (!res.ok) {
        st->statusText = tr(StrId::OcrStatusFail);
    } else if (res.lines.empty()) {
        st->statusText = tr(StrId::OcrStatusEmpty);
    } else {
        wchar_t status[96]{};
        swprintf_s(status, tr(StrId::OcrStatusLineFmt),
                   res.lines.size(), res.msFind + res.msRead,
                   st->hasTable ? tr(StrId::OcrStatusTableSuffix) : L"");
        st->statusText = status;
    }

    if (st->hasTable) {
        ShowWindow(st->btnTable, SW_SHOW);
        ShowWindow(st->btnMd, SW_SHOW);
        SendMessageW(st->btnTable, BM_SETCHECK, BST_CHECKED, 0);
        SendMessageW(st->btnMd, BM_SETCHECK, st->asMd ? BST_CHECKED : BST_UNCHECKED, 0);
        if (st->asMd) st->mdText = buildMarkdownTable(st->tabText);
    } else {
        ShowWindow(st->btnTable, SW_HIDE);
        ShowWindow(st->btnMd, SW_HIDE);
    }

    if (!res.ok) {
        rebuildEditControl(st, res.error.empty() ? tr(StrId::ErrOcrFail) : res.error.c_str());
    } else {
        rebuildEditControl(st, nullptr);
    }
    if (st->btnCopy) EnableWindow(st->btnCopy, (res.ok && !st->plainText.empty()) ? TRUE : FALSE);

    // 表格模式按真实列宽自适应扩展宽度（参考 sniplite 第 921 行），普通文本保持紧凑不遮挡选区
    st->wantW = (st->hasTable && st->tablePx > 0)
        ? std::min(st->tablePx + px(st, 10.0f) + GetSystemMetrics(SM_CXVSCROLL) + px(st, 16.0f), px(st, 680.0f))
        : 0;
    panelMove(st, autoCloseOnBlur);
    if (autoCloseOnBlur) SetForegroundWindow(st->hwnd);
}

void showOcrResultPanel(HINSTANCE hInst, HWND owner, const OcrResult& res, POINT anchorScreen,
                        bool autoCloseOnBlur, std::function<void()> onCopied) {
    showOcrResultPanel(hInst, owner, res, rectFromAnchorPoint(anchorScreen), autoCloseOnBlur, std::move(onCopied));
}

void showTranslateResultPanel(HINSTANCE hInst, HWND owner,
                              const std::wstring& direction,
                              const std::wstring& translatedText,
                              const std::wstring& bilingualText,
                              size_t lineCount, double totalMs,
                              RECT anchorRectScreen,
                              bool autoCloseOnBlur,
                              std::function<void()> onCopied,
                              const std::wstring& translatedTableText) {
    PanelState* st = ensurePanel(hInst, owner, anchorRectScreen, true, autoCloseOnBlur, std::move(onCopied));
    if (!st) return;

    st->loading = false;
    st->plainText = translatedText;
    st->bilingualText = bilingualText;
    st->tabText = translatedTableText;
    st->mdText.clear();
    st->hasTable = (lineCount > 0 && !translatedTableText.empty());
    st->asBilingual = gLastBilingualPref;
    // 若识别为表格且用户当前未开启双语对照，默认展示译文表格（与 OCR 侧边栏体验 100% 对齐）
    st->asTable = (st->hasTable && !st->asBilingual);
    st->asMd = st->asTable ? gLastMdPref : false;

    if (lineCount == 0 && translatedText.empty()) {
        st->statusText = tr(StrId::ErrNoTransText);
    } else if (lineCount == 0) {
        st->statusText = tr(StrId::OcrStatusTransNotReady);
    } else {
        const wchar_t* dirLabel = (_wcsicmp(direction.c_str(), L"zh-en") == 0) ? tr(StrId::OcrDirZhEn) : tr(StrId::OcrDirEnZh);
        wchar_t status[160]{};
        swprintf_s(status, tr(StrId::OcrTransStatusFmt), dirLabel, lineCount, totalMs);
        st->statusText = status;
        if (st->hasTable) st->statusText += tr(StrId::OcrStatusTableSuffix);
    }

    if (lineCount > 0) {
        ShowWindow(st->btnBilingual, SW_SHOW);
        SendMessageW(st->btnBilingual, BM_SETCHECK, st->asBilingual ? BST_CHECKED : BST_UNCHECKED, 0);
    } else {
        ShowWindow(st->btnBilingual, SW_HIDE);
    }

    if (st->hasTable) {
        ShowWindow(st->btnTable, SW_SHOW);
        SendMessageW(st->btnTable, BM_SETCHECK, st->asTable ? BST_CHECKED : BST_UNCHECKED, 0);
        ShowWindow(st->btnMd, st->asTable ? SW_SHOW : SW_HIDE);
        SendMessageW(st->btnMd, BM_SETCHECK, st->asMd ? BST_CHECKED : BST_UNCHECKED, 0);
        if (st->asTable && st->asMd) st->mdText = buildMarkdownTable(st->tabText);
    } else {
        ShowWindow(st->btnTable, SW_HIDE);
        ShowWindow(st->btnMd, SW_HIDE);
    }

    rebuildEditControl(st, nullptr);
    if (st->btnCopy) EnableWindow(st->btnCopy, (lineCount > 0 && !st->plainText.empty()) ? TRUE : FALSE);

    int minW = st->hasTable ? px(st, 480.0f) : px(st, 440.0f);
    st->wantW = (st->asTable && st->tablePx > 0)
        ? std::max(minW, std::min(st->tablePx + px(st, 10.0f) + GetSystemMetrics(SM_CXVSCROLL) + px(st, 16.0f), px(st, 720.0f)))
        : minW;
    panelMove(st, autoCloseOnBlur);
    if (autoCloseOnBlur) SetForegroundWindow(st->hwnd);
}

void showTranslateResultPanel(HINSTANCE hInst, HWND owner,
                              const std::wstring& direction,
                              const std::wstring& translatedText,
                              const std::wstring& bilingualText,
                              size_t lineCount, double totalMs,
                              POINT anchorScreen,
                              bool autoCloseOnBlur,
                              std::function<void()> onCopied,
                              const std::wstring& translatedTableText) {
    showTranslateResultPanel(hInst, owner, direction, translatedText, bilingualText,
                             lineCount, totalMs, rectFromAnchorPoint(anchorScreen),
                             autoCloseOnBlur, std::move(onCopied), translatedTableText);
}

std::vector<std::wstring> extractTsvNonEmptyCells(const std::wstring& tsv) {
    std::vector<std::wstring> cells;
    if (tsv.empty()) return cells;
    const size_t n = tsv.size();
    size_t p = 0;
    while (p < n) {
        size_t q = p;
        while (q < n && tsv[q] != L'\t' && tsv[q] != L'\r' && tsv[q] != L'\n') ++q;
        if (q > p) {
            std::wstring cell = tsv.substr(p, q - p);
            bool hasNonSpace = false;
            for (wchar_t ch : cell) {
                if (ch != L' ' && ch != L'\u3000') { hasNonSpace = true; break; }
            }
            if (hasNonSpace) cells.push_back(std::move(cell));
        }
        p = q;
        if (p < n && tsv[p] == L'\t') {
            ++p;
        } else {
            while (p < n && (tsv[p] == L'\r' || tsv[p] == L'\n')) ++p;
        }
    }
    return cells;
}

std::wstring rebuildTsvWithTranslatedCells(const std::wstring& srcTsv,
                                           const std::vector<std::wstring>& translatedCells) {
    if (srcTsv.empty()) return {};
    std::wstring out;
    out.reserve(srcTsv.size() * 2);
    const size_t n = srcTsv.size();
    size_t p = 0;
    size_t cellIdx = 0;
    while (p < n) {
        size_t q = p;
        while (q < n && srcTsv[q] != L'\t' && srcTsv[q] != L'\r' && srcTsv[q] != L'\n') ++q;
        if (q > p) {
            std::wstring cell = srcTsv.substr(p, q - p);
            bool hasNonSpace = false;
            for (wchar_t ch : cell) {
                if (ch != L' ' && ch != L'\u3000') { hasNonSpace = true; break; }
            }
            if (hasNonSpace && cellIdx < translatedCells.size()) {
                // 清理译文中偶发的制表符/换行，保证严格单格对齐
                for (wchar_t ch : translatedCells[cellIdx]) {
                    if (ch == L'\t' || ch == L'\r' || ch == L'\n') out.push_back(L' ');
                    else out.push_back(ch);
                }
                ++cellIdx;
            } else {
                out += cell;
            }
        }
        p = q;
        if (p < n && srcTsv[p] == L'\t') {
            out.push_back(L'\t');
            ++p;
        } else {
            bool hadNl = false;
            while (p < n && (srcTsv[p] == L'\r' || srcTsv[p] == L'\n')) {
                hadNl = true;
                ++p;
            }
            if (hadNl && p < n) out += L"\r\n";
        }
    }
    return out;
}

} // namespace yg
