#include "settings_window.h"
#include "lang.h"
#include "history.h"
#include "capture.h"
#include "translate_online.h"
#include <unordered_map>
#include <ctime>
#include <filesystem>
#include <cwctype>
#include <thread>

namespace yg {

namespace {

constexpr wchar_t kSettingsClass[] = L"YGShot_SettingsWindow";
constexpr wchar_t kPreviewClass[]  = L"YGShot_ShotPreviewWindow";
constexpr wchar_t kPromptClass[]   = L"YGShot_GroupPromptDlg";
constexpr UINT_PTR kTimerPreview    = 1;
constexpr UINT_PTR kTimerCopyToast  = 2;
constexpr UINT WM_APP_REC_COMMIT    = WM_APP + 31;
constexpr UINT WM_APP_REC_CANCEL    = WM_APP + 32;
constexpr UINT WM_APP_REC_CLEAR     = WM_APP + 33;
constexpr UINT WM_APP_REC_REPAINT     = WM_APP + 34;
constexpr UINT WM_APP_TRANS_TEST_DONE = WM_APP + 35;
constexpr int IDC_SEARCH_EDIT         = 6101;
constexpr int IDC_TAG_MODAL_EDIT      = 6102;
constexpr int IDC_TRANS_URL_EDIT      = 6103;
constexpr int IDC_TRANS_MODEL_EDIT    = 6104;
constexpr int IDC_TRANS_KEY_EDIT      = 6105;
constexpr int IDC_TRANS_PROMPT_EDIT   = 6106;
constexpr int IDC_PROMPT_EDIT       = 6201;
constexpr int IDC_PROMPT_OK         = 6202;
constexpr int IDC_PROMPT_CANCEL     = 6203;

// 分组与标签上限（方案 A：防溢出、防撑爆界面）
constexpr size_t kMaxCustomGroups   = 10;
constexpr size_t kMaxGroupNameLen   = 8;
constexpr size_t kMaxTagsPerImage   = 8;
constexpr size_t kMaxTagLen         = 12;

// 配色（参考 SnowAir 现代浅色卡片风格）
constexpr uint32_t kColCanvas       = 0xF4F5F7;
constexpr uint32_t kColCard         = 0xFFFFFF;
constexpr uint32_t kColBorder       = 0xE5E7EB;
constexpr uint32_t kColBorderHover  = 0x94A3B8;
constexpr uint32_t kColNavSel       = 0xE5E7EB;
constexpr uint32_t kColNavHover     = 0xECEEF2;
constexpr uint32_t kColTextPrimary  = 0x171717;
constexpr uint32_t kColTextSecond   = 0x737373;
constexpr uint32_t kColTextMuted    = 0xA3A3A3;
constexpr uint32_t kColAccent       = 0x0284C7;
constexpr uint32_t kColAccentBg     = 0xE0F2FE;
constexpr uint32_t kColPillBar      = 0xF3F4F6;
constexpr uint32_t kColPillActive   = 0x171717;
constexpr uint32_t kColThumbBg      = 0xF5F6F8;
constexpr uint32_t kColSuccess      = 0x10B981;
constexpr uint32_t kColDanger       = 0xEF4444;
constexpr uint32_t kColDangerHover  = 0xDC2626;
constexpr uint32_t kColSwitchOff    = 0xCBD5E1;

bool ptInF(POINT pt, const D2D1_RECT_F& r) {
    return pt.x >= r.left && pt.x <= r.right && pt.y >= r.top && pt.y <= r.bottom;
}

std::wstring trimSpaceW(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && std::iswspace(s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

// ==================== 轻量模态输入小窗（新建 / 重命名自定义分组） ====================
struct PromptDlgState {
    HWND hwnd = nullptr;
    HWND edt = nullptr;
    HFONT font = nullptr;
    bool accepted = false;
    bool done = false;
    std::wstring result;
};

LRESULT CALLBACK promptWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<PromptDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_NCCREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        st = static_cast<PromptDlgState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        break;
    }
    case WM_COMMAND:
        if (st) {
            if (LOWORD(wp) == IDC_PROMPT_OK) {
                int len = GetWindowTextLengthW(st->edt);
                std::wstring v(static_cast<size_t>(std::max(0, len)) + 1, L'\0');
                if (len > 0) GetWindowTextW(st->edt, v.data(), len + 1);
                v.resize(static_cast<size_t>(std::max(0, len)));
                v = trimSpaceW(v);
                // 去除竖线分隔符防止破坏 INI 列表格式，并兜底限制最大 8 字符
                v.erase(std::remove(v.begin(), v.end(), L'|'), v.end());
                if (v.size() > kMaxGroupNameLen) v.resize(kMaxGroupNameLen);
                if (!v.empty()) {
                    st->result = std::move(v);
                    st->accepted = true;
                    st->done = true;
                }
                return 0;
            }
            if (LOWORD(wp) == IDC_PROMPT_CANCEL) {
                st->done = true;
                return 0;
            }
        }
        break;
    case WM_CLOSE:
        if (st) st->done = true;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool promptGroupName(HINSTANCE hInst, HWND owner, float dpi, const wchar_t* title,
                     const std::wstring& initial, std::wstring& outName) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = promptWndProc;
        wc.hInstance = hInst;
        wc.hIcon = loadAppIconShared(hInst, false);
        wc.hIconSm = loadAppIconShared(hInst, true);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = kPromptClass;
        RegisterClassExW(&wc);
        reg = true;
    }

    int w = static_cast<int>(std::lround(310.0f * dpi));
    int h = static_cast<int>(std::lround(142.0f * dpi));
    RECT ow{};
    if (owner) GetWindowRect(owner, &ow);
    int x = (ow.left + ow.right - w) / 2;
    int y = (ow.top + ow.bottom - h) / 2;

    PromptDlgState st;
    st.hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME, kPromptClass, title,
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, w, h, owner, nullptr, hInst, &st);
    if (!st.hwnd) return false;

    st.font = CreateFontW(-static_cast<int>(std::lround(13.0f * dpi)), 0, 0, 0, FW_NORMAL,
                          FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");

    RECT cli{};
    GetClientRect(st.hwnd, &cli);
    int cw = rectW(cli), ch = rectH(cli);
    int pad = static_cast<int>(std::lround(16.0f * dpi));
    int edH = static_cast<int>(std::lround(28.0f * dpi));
    int btnW = static_cast<int>(std::lround(74.0f * dpi));
    int btnH = static_cast<int>(std::lround(28.0f * dpi));

    st.edt = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", initial.c_str(),
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                             pad, pad, cw - pad * 2, edH, st.hwnd,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROMPT_EDIT)), hInst, nullptr);
    HWND bOk = CreateWindowExW(0, L"BUTTON", tr(StrId::BtnOk),
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                               cw - pad - btnW * 2 - static_cast<int>(8 * dpi), ch - pad - btnH, btnW, btnH,
                               st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROMPT_OK)), hInst, nullptr);
    HWND bCan = CreateWindowExW(0, L"BUTTON", tr(StrId::BtnCancel),
                                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                cw - pad - btnW, ch - pad - btnH, btnW, btnH,
                                st.hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROMPT_CANCEL)), hInst, nullptr);

    SendMessageW(st.edt, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), FALSE);
    SendMessageW(bOk, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), FALSE);
    SendMessageW(bCan, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), FALSE);
    SendMessageW(st.edt, EM_SETLIMITTEXT, static_cast<WPARAM>(kMaxGroupNameLen), 0);
    SendMessageW(st.edt, EM_SETSEL, 0, -1);

    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(st.hwnd, SW_SHOW);
    SetFocus(st.edt);

    MSG msg{};
    while (!st.done) {
        BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm <= 0) {
            // 0 = WM_QUIT，必须重新投递回主消息循环避免程序假死无法退出；-1 = 错误安全退出
            if (gm == 0) PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if (msg.message == WM_KEYDOWN) {
            if (msg.wParam == VK_RETURN) {
                SendMessageW(st.hwnd, WM_COMMAND, MAKEWPARAM(IDC_PROMPT_OK, BN_CLICKED), 0);
                continue;
            }
            if (msg.wParam == VK_ESCAPE) {
                st.done = true;
                break;
            }
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    DestroyWindow(st.hwnd);
    if (st.font) DeleteObject(st.font);

    if (st.accepted && !st.result.empty()) {
        outName = std::move(st.result);
        return true;
    }
    return false;
}

// ==================== 独立悬停大图预览小窗（复刻 SnowAir ShotPreviewWindow） ====================
struct PreviewPopup {
    HWND hwnd = nullptr;
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1Bitmap> bmp;
    uint64_t shownId = 0;

    void ensureClass(HINSTANCE hInst) {
        static bool reg = false;
        if (reg) return;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = kPreviewClass;
        RegisterClassExW(&wc);
        reg = true;
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<PreviewPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<PreviewPopup*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        if (msg == WM_NCHITTEST) return HTTRANSPARENT;
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT && self) {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            self->render();
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void ensureRt(int w, int h) {
        if (!rt) {
            D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
            D2D1_HWND_RENDER_TARGET_PROPERTIES hprops = D2D1::HwndRenderTargetProperties(
                hwnd, D2D1::SizeU(static_cast<UINT32>(w), static_cast<UINT32>(h)));
            if (SUCCEEDED(gfx().d2d->CreateHwndRenderTarget(props, hprops, &rt))) {
                rt->SetDpi(96.0f, 96.0f); // 严格 1:1 物理像素，防止高 DPI 二次缩放
                rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            }
        } else {
            rt->Resize(D2D1::SizeU(static_cast<UINT32>(w), static_cast<UINT32>(h)));
        }
    }

    void render() {
        if (!hwnd || !bmp || !gfx().init()) return;
        RECT rc{};
        GetClientRect(hwnd, &rc);
        int w = std::max(1, rectW(rc));
        int h = std::max(1, rectH(rc));
        ensureRt(w, h);
        if (!rt) return;

        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0x0F172A, 1.0f));
        rt->DrawBitmap(bmp.Get(), D2D1::RectF(1.0f, 1.0f, (float)w - 1.0f, (float)h - 1.0f),
                       1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        ComPtr<ID2D1SolidColorBrush> bd;
        if (SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0x38BDF8, 0.9f), &bd))) {
            rt->DrawRectangle(D2D1::RectF(0.5f, 0.5f, (float)w - 0.5f, (float)h - 0.5f), bd.Get(), 1.0f);
        }
        if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
            bmp.Reset();
            rt.Reset();
        }
    }

    void show(HINSTANCE hInst, HWND settingsHwnd, uint64_t entryId, const std::wstring& path) {
        if (!settingsHwnd || path.empty() || !gfx().init()) return;
        if (shownId == entryId && hwnd && IsWindowVisible(hwnd)) return;

        ImageBuffer img;
        if (!loadImageFromFile(path, img) || img.empty()) {
            hide();
            return;
        }

        RECT hostRc{};
        GetWindowRect(settingsHwnd, &hostRc);
        HMONITOR mon = MonitorFromRect(&hostRc, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (!mon || !GetMonitorInfoW(mon, &mi)) return;
        const RECT work = mi.rcWork;
        const int gap = 10;
        int spaceRight = work.right - hostRc.right - gap - 8;
        int spaceLeft  = hostRc.left - work.left - gap - 8;
        bool placeRight = (spaceRight >= spaceLeft);
        int availW = std::max(180, placeRight ? spaceRight : spaceLeft);
        int availH = std::max(180, rectH(work) - 24);
        int maxW = std::min(availW, 640);
        int maxH = std::min(availH, 640);

        float scale = std::min(1.0f, std::min(static_cast<float>(maxW) / img.width,
                                              static_cast<float>(maxH) / img.height));
        int pw = std::max(80, static_cast<int>(std::lround(img.width * scale))) + 2;
        int ph = std::max(60, static_cast<int>(std::lround(img.height * scale))) + 2;

        int px = placeRight ? (hostRc.right + gap) : (hostRc.left - gap - pw);
        px = std::clamp<int>(px, work.left + 6, std::max<int>(work.left + 6, work.right - pw - 6));
        int py = (hostRc.top + hostRc.bottom - ph) / 2;
        py = std::clamp<int>(py, work.top + 6, std::max<int>(work.top + 6, work.bottom - ph - 6));

        ensureClass(hInst);
        if (!hwnd) {
            hwnd = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                kPreviewClass, L"", WS_POPUP,
                px, py, pw, ph, settingsHwnd, nullptr, hInst, this);
            if (!hwnd) return;
            int corner = 2; // DWMWCP_ROUND
            DwmSetWindowAttribute(hwnd, 33, &corner, sizeof(corner));
        } else {
            SetWindowPos(hwnd, HWND_TOPMOST, px, py, pw, ph, SWP_NOACTIVATE);
        }

        ensureRt(pw, ph);
        if (!rt) return;

        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        bmp.Reset();
        if (FAILED(rt->CreateBitmap(D2D1::SizeU(img.width, img.height),
                                    img.pixels.data(), static_cast<UINT32>(img.stride()), bp, &bmp))) {
            return;
        }
        shownId = entryId;
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }

    void hide() {
        shownId = 0;
        if (hwnd && IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
    }

    void destroy() {
        bmp.Reset();
        rt.Reset();
        if (hwnd) {
            DestroyWindow(hwnd);
            hwnd = nullptr;
        }
        shownId = 0;
    }
};

// ==================== 设置中心主状态 ====================
struct GroupPill {
    int kind = 0; // 0=全部, 3=自定义分组, 4=新建(+), 5=溢出更多分组(>>)
    int customIdx = -1;
    std::wstring label;
    D2D1_RECT_F rc{};
};

struct TagChip {
    std::wstring label;
    D2D1_RECT_F rc{};
};

enum class InlineMenuKind { None, OverflowGroups, CardGroup, GroupContext };

struct InlineMenuItem {
    std::wstring label;
    int cmd = 0;
    bool checked = false;
    bool disabled = false;
    bool danger = false;
    bool separatorAfter = false;
    D2D1_RECT_F rc{};
};

struct CardLayout {
    int entryIdx = -1;
    D2D1_RECT_F card{};
    D2D1_RECT_F header{};
    D2D1_RECT_F thumb{};
    D2D1_RECT_F footer{};
    D2D1_RECT_F rcSourceTag{};
    std::vector<TagChip> tagChips;
    bool firstTagTruncated = false;
    D2D1_RECT_F rcMoreTag{};
    D2D1_RECT_F rcAddTag{};
    D2D1_RECT_F btnCopy{};
    D2D1_RECT_F btnPin{};
    D2D1_RECT_F btnGroup{};
    D2D1_RECT_F btnDel{};
};

struct SettingsWinState {
    HWND hwnd = nullptr;
    HINSTANCE hInst = nullptr;
    SettingsWindowCallbacks cb;
    float dpi = 1.0f;
    int winW = 0;
    int winH = 0;

    // 复用图形资源，消除每帧重复创建造成的点击/滑动卡顿
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1SolidColorBrush> dynBrush;
    ComPtr<IDWriteTextFormat> fmtTitle;     // 15.5 bold
    ComPtr<IDWriteTextFormat> fmtHead;      // 13.5 bold
    ComPtr<IDWriteTextFormat> fmtBody;      // 12.5 normal
    ComPtr<IDWriteTextFormat> fmtBodyBold;  // 12.5 bold
    ComPtr<IDWriteTextFormat> fmtSmall;     // 11.2 normal
    ComPtr<IDWriteTextFormat> fmtSmallBold; // 11.0 bold
    std::unordered_map<uint64_t, ComPtr<ID2D1Bitmap>> thumbCache;

    SettingsPage page = SettingsPage::General;
    AppSettings settings;
    bool autoStart = false;
    bool capHkOk = true;
    bool canHkOk = true;
    bool recHkOk = true;
    bool pinClipHkOk = true;
    bool colHkOk = true;

    int recordingSlot = -1; // -1=无, 0=截图, 1=画布, 2=画布穿透, 3=屏幕录制, 4=贴图剪贴板, 5=截图收藏夹
    int rejectedSlot = -1;  // 上次因「系统保留键」被拒绝录入的行，用于持续显示红字
    HotkeySpec recPeak{};
    bool recCommitPending = false;
    bool recSuppressNextRUp = false;
    HHOOK recKeyHook = nullptr;
    bool hotkeysSuspended = false;

    // 收藏夹分组 & 筛选状态
    // activeGroupKind: 0=全部, 3=自定义分组(看 activeCustomGroup)
    int activeGroupKind = 0;
    std::wstring activeCustomGroup;
    bool filterBarOpen = false;
    int timeFilter = 0; // 0=全部, 1=今天, 2=近7天, 3=近30天
    std::wstring searchQuery;

    HWND edtSearch = nullptr;
    HWND edtTagInput = nullptr;
    HWND edtTransUrl = nullptr;
    HWND edtTransModel = nullptr;
    HWND edtTransKey = nullptr;
    HWND edtTransPrompt = nullptr;
    bool transEditUpdating = false;
    int hoverTransProv = -1;
    bool hoverTransTest = false;
    bool hoverTransResetPrompt = false;
    bool transTesting = false;
    uint32_t transTestSeq = 0;
    bool transTestOk = false;
    std::wstring transTestMsg;
    WNDPROC origTagEditProc = nullptr;
    HFONT searchFont = nullptr;
    HBRUSH searchBgBrush = nullptr;
    std::vector<HistoryEntry> entries;
    float scrollY = 0.0f;
    float maxScrollY = 0.0f;
    bool draggingScroll = false;
    float scrollDragStartY = 0.0f;
    float scrollDragStartVal = 0.0f;

    // 页内「自定义标签」模态弹窗状态（1:1 复刻 SnowAir：空格分隔多标签）
    bool tagModalOpen = false;
    bool tagInputUpdating = false;
    uint64_t tagModalEntryId = 0;
    std::vector<std::wstring> tagModalTags;
    std::vector<TagChip> tagModalChips;
    D2D1_RECT_F rcTagModalBox{};
    D2D1_RECT_F rcTagModalInputBox{};
    D2D1_RECT_F rcTagModalEdit{};
    D2D1_RECT_F rcTagModalLimitHint{};
    D2D1_RECT_F rcTagModalCancel{};
    D2D1_RECT_F rcTagModalOk{};
    int hoverTagModalBtn = -1;   // -1=无, 0=取消, 1=确认
    int hoverTagModalChip = -1;  // 悬停在模态框内第几个标签胶囊

    // 点击 >> 展开显示卡片全部标签的轻量气泡浮层
    uint64_t tagPopoverEntryId = 0;
    D2D1_RECT_F rcTagPopover{};
    std::vector<TagChip> tagPopoverChips;
    D2D1_RECT_F rcTagPopoverAdd{};
    int hoverTagPopoverIdx = -1; // -1=无, -2=+, >=0=标签胶囊下标

    // 通用页内 Direct2D 自绘圆角菜单（替代 Win32 灰色右键/下拉菜单：顶部分组 >>、卡片分组、分组右键）
    InlineMenuKind menuKind = InlineMenuKind::None;
    uint64_t menuTargetEntryId = 0;
    int menuTargetGroupIdx = -1;
    D2D1_RECT_F rcMenuBox{};
    std::vector<InlineMenuItem> menuItems;
    int hoverMenuIdx = -1;

    // 悬停状态
    int hoverNav = -1;
    int hoverGeneral = -1;     // 0=autoStart, 1=lang, 2=autoSaveCollection, 3=ocrModePanel, 4=ocrModeOverlay, 5=smartSelection
    int hoverHotkey = -1;      // 0=capBox, 1=capReset, 2=canBox, 3=canReset, 4=passBox, 5=passReset, 6=resetAll
    int hoverGroupPill = -1;   // groupPills 索引
    bool hoverFilterBtn = false;
    int hoverTimePill = -1;    // 0..3
    int hoverFooterBtn = -1;   // 0=openDir, 1=clearAll
    int hoverCardIdx = -1;     // entries 索引
    int hoverCardAct = -1;     // -1=thumb, 0=copy, 1=pin, 2=group, 3=del, 4=tagRow
    int hoverCardTagIdx = -1;  // 当 hoverCardAct == 4 时，-4=>>, -2=+, -3=来源标签, >=0=自定义标签下标
    bool hoverSearchClear = false;
    bool hoverAboutGithub = false;

    // 关于页 QQ 群二维码：从 EXE 内嵌 PNG 资源解码一次并缓存 D2D 位图（窗口重建时释放）
    ComPtr<ID2D1Bitmap> qqBmp;
    bool qqLoadTried = false;

    uint64_t copyToastId = 0;
    uint64_t pendingPreviewId = 0;
    PreviewPopup preview;

    // 布局热点
    D2D1_RECT_F navRects[5]{};
    D2D1_RECT_F cardBox{};
    D2D1_RECT_F rcAboutGithub{};
    D2D1_RECT_F rcAutoSwitch{};
    D2D1_RECT_F rcAutoSaveSwitch{};
    D2D1_RECT_F rcSmartSelSwitch{};
    D2D1_RECT_F rcOcrModeBar{};
    D2D1_RECT_F rcOcrModePanel{};
    D2D1_RECT_F rcOcrModeOverlay{};
    D2D1_RECT_F rcLangCombo{};
    bool langDropdownOpen = false;
    int hoverLangItem = -1; // -1=无, 0=自动, 1..LG_COUNT=具体语言
    D2D1_RECT_F rcLangDropBox{};
    D2D1_RECT_F rcLangItems[LG_COUNT + 1]{};
    D2D1_RECT_F rcHkCapBox{};
    D2D1_RECT_F rcHkCapReset{};
    D2D1_RECT_F rcHkCanBox{};
    D2D1_RECT_F rcHkCanReset{};
    D2D1_RECT_F rcHkPassBox{};
    D2D1_RECT_F rcHkPassReset{};
    D2D1_RECT_F rcHkRecBox{};
    D2D1_RECT_F rcHkRecReset{};
    D2D1_RECT_F rcHkPinClipBox{};
    D2D1_RECT_F rcHkPinClipReset{};
    D2D1_RECT_F rcHkColBox{};
    D2D1_RECT_F rcHkColReset{};
    D2D1_RECT_F rcHkResetAll{};
    D2D1_RECT_F rcHkViewport{};
    float hkCardRight = 0.0f;
    D2D1_RECT_F rcTransProvBtns[4]{};
    D2D1_RECT_F rcTransUrlBox{};
    D2D1_RECT_F rcTransModelBox{};
    D2D1_RECT_F rcTransKeyBox{};
    D2D1_RECT_F rcTransPromptBox{};
    D2D1_RECT_F rcTransResetPrompt{};
    D2D1_RECT_F rcTransTestBtn{};
    D2D1_RECT_F rcTransTestMsg{};
    D2D1_RECT_F rcGroupBar{};
    std::vector<GroupPill> groupPills;
    std::vector<int> overflowGroupIdxs;
    D2D1_RECT_F rcFilterBtn{};
    D2D1_RECT_F rcTimePills[4]{};
    D2D1_RECT_F rcSearchBox{};
    D2D1_RECT_F rcSearchClear{};
    D2D1_RECT_F rcGridViewport{};
    D2D1_RECT_F rcScrollTrack{};
    D2D1_RECT_F rcScrollThumb{};
    D2D1_RECT_F rcOpenDir{};
    D2D1_RECT_F rcClearAll{};
    std::vector<CardLayout> cardLayouts;
};

SettingsWinState* gSettingsWin = nullptr;

ComPtr<IDWriteTextFormat> makeCachedFmt(float sizePx, bool bold) {
    ComPtr<IDWriteTextFormat> fmt;
    if (!gfx().init()) return nullptr;
    if (FAILED(gfx().dwrite->CreateTextFormat(L"Microsoft YaHei UI", nullptr,
                                              bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                              sizePx, L"zh-CN", &fmt))) {
        return nullptr;
    }
    fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    ComPtr<IDWriteInlineObject> ellip;
    if (SUCCEEDED(gfx().dwrite->CreateEllipsisTrimmingSign(fmt.Get(), &ellip))) {
        DWRITE_TRIMMING tr{};
        tr.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        fmt->SetTrimming(&tr, ellip.Get());
    }
    return fmt;
}

void ensureCachedFormats(SettingsWinState* st, bool force = false) {
    if (!st || (st->fmtBody && !force)) return;
    const float d = st->dpi;
    st->fmtTitle     = makeCachedFmt(15.5f * d, true);
    st->fmtHead      = makeCachedFmt(13.2f * d, true);
    st->fmtBody      = makeCachedFmt(12.2f * d, false);
    st->fmtBodyBold  = makeCachedFmt(12.2f * d, true);
    st->fmtSmall     = makeCachedFmt(11.0f * d, false);
    st->fmtSmallBold = makeCachedFmt(10.8f * d, true);
}

float measureSingleLineW(IDWriteTextFormat* fmt, const std::wstring& s) {
    if (!fmt || s.empty() || !gfx().init()) return 0.0f;
    struct Entry {
        IDWriteTextFormat* fmt = nullptr;
        float fontSize = 0.0f;
        std::wstring text;
        float width = 0.0f;
    };
    thread_local std::vector<Entry> cache;
    const float fontSize = fmt->GetFontSize();
    for (const auto& e : cache) {
        if (e.fmt == fmt && e.fontSize == fontSize && e.text == s) return e.width;
    }
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(gfx().dwrite->CreateTextLayout(s.c_str(), static_cast<UINT32>(s.size()), fmt, 2000.0f, 100.0f, &layout))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS tm{};
    layout->GetMetrics(&tm);
    if (cache.size() >= 256) cache.clear();
    cache.push_back(Entry{ fmt, fontSize, s, tm.widthIncludingTrailingWhitespace });
    return tm.widthIncludingTrailingWhitespace;
}

ID2D1SolidColorBrush* setBrush(SettingsWinState* st, uint32_t rgb, float alpha = 1.0f) {
    if (!st || !st->rt) return nullptr;
    if (!st->dynBrush) {
        st->rt->CreateSolidColorBrush(colorFromRGB(rgb, alpha), &st->dynBrush);
    } else {
        st->dynBrush->SetColor(colorFromRGB(rgb, alpha));
    }
    return st->dynBrush.Get();
}

void drawTextFast(SettingsWinState* st, IDWriteTextFormat* fmt, const std::wstring& s,
                  const D2D1_RECT_F& rc, uint32_t rgb,
                  DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING) {
    if (!st || !st->rt || !fmt || s.empty()) return;
    fmt->SetTextAlignment(align);
    if (auto* br = setBrush(st, rgb)) {
        st->rt->DrawTextW(s.c_str(), static_cast<UINT32>(s.size()), fmt, rc, br);
    }
}

void setHotkeysSuspended(SettingsWinState* st, bool suspend) {
    if (!st || st->hotkeysSuspended == suspend) return;
    st->hotkeysSuspended = suspend;
    if (st->cb.onSuspendHotkeys) st->cb.onSuspendHotkeys(suspend);
}

void applyAndSaveSettings(SettingsWinState* st);
void cancelRecording(SettingsWinState* st);

bool hotkeyHasVk(const HotkeySpec& hk, UINT vk) {
    if (UINT mb = modBitFromVk(vk)) return (hk.mods & mb) != 0;
    return hk.vk == vk || hk.vk2 == vk || hk.vk3 == vk;
}

bool appendKeyToHotkey(HotkeySpec& hk, UINT vk) {
    if (hk.totalCount() >= 3) return false;
    if (UINT mb = modBitFromVk(vk)) {
        if (hk.mods & mb) return false;
        hk.mods |= mb;
        return normalizeHotkey(hk);
    }
    if (!isMouseHotkeyVk(vk) && !isSupportedHotkeyVk(vk)) return false;
    if (isMouseHotkeyVk(vk) && (hk.hasMouse() || hk.empty())) return false;
    if (hk.vk == vk || hk.vk2 == vk || hk.vk3 == vk) return false;
    if (hk.vk == 0) hk.vk = vk;
    else if (hk.vk2 == 0) hk.vk2 = vk;
    else if (hk.vk3 == 0) hk.vk3 = vk;
    else return false;
    return normalizeHotkey(hk);
}

LRESULT CALLBACK recKeyHookProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gSettingsWin && gSettingsWin->recordingSlot >= 0 &&
        gSettingsWin->hwnd && GetForegroundWindow() == gSettingsWin->hwnd) {
        auto* st = gSettingsWin;
        const auto* ks = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        const UINT vk = ks->vkCode;
        if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN) {
            if (st->recCommitPending) return 1;
            if (vk == VK_ESCAPE && st->recPeak.empty()) {
                st->recCommitPending = true;
                PostMessageW(st->hwnd, WM_APP_REC_CANCEL, 0, 0);
                return 1;
            }
            if ((vk == VK_BACK || vk == VK_DELETE) && st->recPeak.empty()) {
                st->recCommitPending = true;
                PostMessageW(st->hwnd, WM_APP_REC_CLEAR, 0, 0);
                return 1;
            }
            if (appendKeyToHotkey(st->recPeak, vk)) {
                if (st->recPeak.totalCount() >= 3) {
                    st->recCommitPending = true;
                    PostMessageW(st->hwnd, WM_APP_REC_COMMIT, 0, 0);
                } else {
                    PostMessageW(st->hwnd, WM_APP_REC_REPAINT, 0, 0);
                }
            }
            return 1; // 录制期间拦截 Win/Alt/Tab 等系统默认动作
        }
        if (wp == WM_KEYUP || wp == WM_SYSKEYUP) {
            if (!st->recCommitPending && !st->recPeak.empty() && hotkeyHasVk(st->recPeak, vk)) {
                st->recCommitPending = true;
                PostMessageW(st->hwnd, WM_APP_REC_COMMIT, 0, 0);
            }
            // KEYUP 始终放行给系统，防止卡键
        }
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void beginRecording(SettingsWinState* st, int slot) {
    if (!st) return;
    if (st->recordingSlot >= 0) cancelRecording(st);
    st->recordingSlot = slot;
    st->rejectedSlot = -1;
    st->recPeak = {};
    st->recCommitPending = false;
    st->recSuppressNextRUp = false;
    setHotkeysSuspended(st, true);
    if (!st->recKeyHook) {
        st->recKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, recKeyHookProc, st->hInst, 0);
    }
}

void commitRecording(SettingsWinState* st, const HotkeySpec& picked) {
    if (!st || st->recordingSlot < 0) return;
    HotkeySpec hk = picked;
    if (!normalizeHotkey(hk)) {
        cancelRecording(st);
        return;
    }
    // 系统保留键：不写入、不保存，只留红字提示（值保持原样）
    if (hotkeyReservedClass(hk) == 2) {
        st->rejectedSlot = st->recordingSlot;
        cancelRecording(st);
        return;
    }
    st->rejectedSlot = -1;
    HotkeySpec* slots[6] = {
        &st->settings.hkCapture, &st->settings.hkCanvas, &st->settings.hkCanvasPass,
        &st->settings.hkRecord, &st->settings.hkPinClipboard, &st->settings.hkCollection
    };
    if (st->recordingSlot >= 0 && st->recordingSlot < 6) {
        for (int i = 0; i < 6; ++i) {
            if (i != st->recordingSlot && *slots[i] == hk) *slots[i] = {};
        }
        *slots[st->recordingSlot] = hk;
    }
    cancelRecording(st);
    applyAndSaveSettings(st);
}

void cancelRecording(SettingsWinState* st) {
    if (!st) return;
    if (st->recKeyHook) {
        UnhookWindowsHookEx(st->recKeyHook);
        st->recKeyHook = nullptr;
    }
    st->recPeak = {};
    st->recCommitPending = false;
    if (st->recordingSlot < 0) return;
    st->recordingSlot = -1;
    setHotkeysSuspended(st, false);
}

void applyAndSaveSettings(SettingsWinState* st) {
    if (!st) return;
    st->rejectedSlot = -1; // 任何一次成功保存都清掉「系统保留键被拒」的红字
    saveAppSettings(st->settings);
    if (st->cb.onApplySettings) {
        st->cb.onApplySettings(st->settings, st->capHkOk, st->canHkOk, st->recHkOk,
                               st->pinClipHkOk, st->colHkOk);
    }
}

void updateSearchControlPlacement(SettingsWinState* st) {
    if (!st) return;
    const float d = st->dpi;
    if (st->edtSearch) {
        if (st->page != SettingsPage::Collection || !st->filterBarOpen || st->tagModalOpen) {
            ShowWindow(st->edtSearch, SW_HIDE);
        } else {
            int x = static_cast<int>(std::lround(st->rcSearchBox.left + 8.0f * d));
            int y = static_cast<int>(std::lround(st->rcSearchBox.top + 5.0f * d));
            int w = std::max(40, static_cast<int>(std::lround((st->rcSearchBox.right - st->rcSearchBox.left) - 28.0f * d)));
            int h = std::max(16, static_cast<int>(std::lround((st->rcSearchBox.bottom - st->rcSearchBox.top) - 9.0f * d)));
            MoveWindow(st->edtSearch, x, y, w, h, TRUE);
            ShowWindow(st->edtSearch, SW_SHOW);
        }
    }
    if (st->edtTagInput) {
        if (st->page != SettingsPage::Collection || !st->tagModalOpen ||
            st->tagModalTags.size() >= kMaxTagsPerImage) {
            if (GetFocus() == st->edtTagInput && st->hwnd) SetFocus(st->hwnd);
            ShowWindow(st->edtTagInput, SW_HIDE);
        } else {
            int x = static_cast<int>(std::lround(st->rcTagModalEdit.left));
            int y = static_cast<int>(std::lround(st->rcTagModalEdit.top));
            int w = std::max(36, static_cast<int>(std::lround(st->rcTagModalEdit.right - st->rcTagModalEdit.left)));
            int h = std::max(18, static_cast<int>(std::lround(st->rcTagModalEdit.bottom - st->rcTagModalEdit.top)));
            MoveWindow(st->edtTagInput, x, y, w, h, TRUE);
            ShowWindow(st->edtTagInput, SW_SHOW);
        }
    }
    const bool showTransEdits = (st->page == SettingsPage::Translate &&
                                 st->settings.translateProvider != TranslateOffline);
    auto placeTransEdit = [&](HWND hEdt, const D2D1_RECT_F& box, float padY) {
        if (!hEdt) return;
        if (!showTransEdits) {
            if (GetFocus() == hEdt && st->hwnd) SetFocus(st->hwnd);
            ShowWindow(hEdt, SW_HIDE);
        } else {
            int x = static_cast<int>(std::lround(box.left + 8.0f * d));
            int y = static_cast<int>(std::lround(box.top + padY * d));
            int w = std::max(60, static_cast<int>(std::lround((box.right - box.left) - 16.0f * d)));
            int h = std::max(16, static_cast<int>(std::lround((box.bottom - box.top) - padY * 2.0f * d)));
            MoveWindow(hEdt, x, y, w, h, TRUE);
            ShowWindow(hEdt, SW_SHOW);
        }
    };
    placeTransEdit(st->edtTransUrl, st->rcTransUrlBox, 5.0f);
    placeTransEdit(st->edtTransModel, st->rcTransModelBox, 5.0f);
    placeTransEdit(st->edtTransKey, st->rcTransKeyBox, 5.0f);
    placeTransEdit(st->edtTransPrompt, st->rcTransPromptBox, 4.0f);
}

std::wstring lfToCrLf(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 32);
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\r') continue;
        if (s[i] == L'\n') out += L"\r\n";
        else out.push_back(s[i]);
    }
    return out;
}

std::wstring crLfToLf(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        if (c != L'\r') out.push_back(c);
    }
    return out;
}

void syncTranslateEditTexts(SettingsWinState* st) {
    if (!st) return;
    st->transEditUpdating = true;
    if (st->edtTransUrl) {
        SetWindowTextW(st->edtTransUrl, st->settings.translateBaseUrl.c_str());
        SendMessageW(st->edtTransUrl, 0x1501 /*EM_SETCUEBANNER*/, TRUE,
                     reinterpret_cast<LPARAM>(tr(StrId::TransUrlPlaceholder)));
    }
    if (st->edtTransModel) {
        SetWindowTextW(st->edtTransModel, st->settings.translateModel.c_str());
        SendMessageW(st->edtTransModel, 0x1501 /*EM_SETCUEBANNER*/, TRUE,
                     reinterpret_cast<LPARAM>(tr(StrId::TransModelPlaceholder)));
    }
    if (st->edtTransKey) {
        SetWindowTextW(st->edtTransKey, st->settings.translateApiKey.c_str());
        const wchar_t* keyHint = (st->settings.translateProvider == TranslateBilibili)
            ? tr(StrId::TransKeyPlaceholderOpt) : tr(StrId::TransKeyPlaceholderReq);
        SendMessageW(st->edtTransKey, 0x1501 /*EM_SETCUEBANNER*/, TRUE,
                     reinterpret_cast<LPARAM>(keyHint));
    }
    if (st->edtTransPrompt) {
        const std::wstring effective = st->settings.translatePrompt.empty()
            ? defaultTranslatePrompt() : st->settings.translatePrompt;
        SetWindowTextW(st->edtTransPrompt, lfToCrLf(effective).c_str());
    }
    st->transEditUpdating = false;
}

void reloadCollectionEntries(SettingsWinState* st) {
    if (!st) return;
    auto all = HistoryStore::instance().search(st->searchQuery);

    std::time_t nowSec = std::time(nullptr);
    std::tm tmNow{};
    localtime_s(&tmNow, &nowSec);
    tmNow.tm_hour = 0; tmNow.tm_min = 0; tmNow.tm_sec = 0;
    int64_t todayStart = static_cast<int64_t>(std::mktime(&tmNow));

    st->entries.clear();
    for (auto& e : all) {
        // 自定义分组过滤（按图片独立 group 字段匹配，不与标签混用）
        if (st->activeGroupKind == 3 && !st->activeCustomGroup.empty()) {
            if (_wcsicmp(e.group.c_str(), st->activeCustomGroup.c_str()) != 0) continue;
        }
        // 时间过滤
        if (st->timeFilter == 1 && e.timestampSec < todayStart) continue;
        if (st->timeFilter == 2 && e.timestampSec < static_cast<int64_t>(nowSec) - 7LL * 86400LL) continue;
        if (st->timeFilter == 3 && e.timestampSec < static_cast<int64_t>(nowSec) - 30LL * 86400LL) continue;
        st->entries.push_back(std::move(e));
    }
}

void computeTagModalLayout(SettingsWinState* st) {
    if (!st || !st->tagModalOpen) return;
    ensureCachedFormats(st);
    const float d = st->dpi;
    const float modalW = std::min(368.0f * d, (st->cardBox.right - st->cardBox.left) - 36.0f * d);
    const float padX = 18.0f * d;
    const float boxInnerW = modalW - padX * 2.0f - 16.0f * d;
    const float chipH = 24.0f * d;
    const float gapX = 6.0f * d;
    const float gapY = 6.0f * d;

    // 先流式测算所有标签胶囊 + 尾部输入框的相对位置与总行数
    struct RelChip { std::wstring label; float x, y, w; };
    std::vector<RelChip> rels;
    float cx = 0.0f, cy = 0.0f;
    for (const auto& t : st->tagModalTags) {
        float cw = std::clamp(measureSingleLineW(st->fmtBody.Get(), t) + 18.0f * d, 32.0f * d, boxInnerW);
        if (cx > 0.0f && cx + cw > boxInnerW) {
            cx = 0.0f;
            cy += chipH + gapY;
        }
        rels.push_back(RelChip{ t, cx, cy, cw });
        cx += cw + gapX;
    }
    const bool atTagLimit = (st->tagModalTags.size() >= kMaxTagsPerImage);
    const float minEditW = 86.0f * d;
    float editRelX = cx;
    float editRelY = cy;
    float editRelW = 0.0f;
    float boxContentBottom = rels.empty() ? chipH : (cy + chipH);
    if (!atTagLimit) {
        if (cx > 0.0f && cx + minEditW > boxInnerW) {
            cx = 0.0f;
            cy += chipH + gapY;
        }
        editRelX = cx;
        editRelY = cy;
        editRelW = std::max(minEditW, boxInnerW - cx);
        boxContentBottom = cy + chipH;
    }
    float inputBoxH = std::max(40.0f * d, boxContentBottom + 16.0f * d);
    float hintH = atTagLimit ? (18.0f * d) : 0.0f;

    float modalH = 18.0f * d + 24.0f * d + 12.0f * d + inputBoxH + hintH + 18.0f * d + 34.0f * d + 18.0f * d;
    float mx = (st->cardBox.left + st->cardBox.right - modalW) * 0.5f;
    float my = (st->cardBox.top + st->cardBox.bottom - modalH) * 0.5f;
    st->rcTagModalBox = D2D1::RectF(mx, my, mx + modalW, my + modalH);

    float ibL = mx + padX;
    float ibT = my + 18.0f * d + 24.0f * d + 12.0f * d;
    st->rcTagModalInputBox = D2D1::RectF(ibL, ibT, mx + modalW - padX, ibT + inputBoxH);
    st->rcTagModalLimitHint = atTagLimit
        ? D2D1::RectF(ibL + 2.0f * d, st->rcTagModalInputBox.bottom + 4.0f * d,
                      st->rcTagModalInputBox.right, st->rcTagModalInputBox.bottom + hintH + 2.0f * d)
        : D2D1::RectF();

    st->tagModalChips.clear();
    for (const auto& r : rels) {
        float x0 = ibL + 8.0f * d + r.x;
        float y0 = ibT + 8.0f * d + r.y;
        st->tagModalChips.push_back(TagChip{ r.label, D2D1::RectF(x0, y0, x0 + r.w, y0 + chipH) });
    }
    st->rcTagModalEdit = atTagLimit
        ? D2D1::RectF()
        : D2D1::RectF(
            ibL + 8.0f * d + editRelX,
            ibT + 8.0f * d + editRelY + 2.0f * d,
            ibL + 8.0f * d + editRelX + editRelW,
            ibT + 8.0f * d + editRelY + chipH - 2.0f * d);

    float btnW = 74.0f * d, btnH = 34.0f * d;
    float btnY = st->rcTagModalBox.bottom - 18.0f * d - btnH;
    st->rcTagModalOk = D2D1::RectF(mx + modalW - padX - btnW, btnY, mx + modalW - padX, btnY + btnH);
    st->rcTagModalCancel = D2D1::RectF(st->rcTagModalOk.left - 10.0f * d - btnW, btnY,
                                       st->rcTagModalOk.left - 10.0f * d, btnY + btnH);
}

void computeTagPopoverLayout(SettingsWinState* st) {
    if (!st) return;
    st->rcTagPopover = {};
    st->tagPopoverChips.clear();
    st->rcTagPopoverAdd = {};
    if (st->page != SettingsPage::Collection || st->tagModalOpen || st->tagPopoverEntryId == 0) return;

    int foundIdx = -1;
    for (int i = 0; i < static_cast<int>(st->entries.size()); ++i) {
        if (st->entries[i].id == st->tagPopoverEntryId) { foundIdx = i; break; }
    }
    if (foundIdx < 0 || foundIdx >= static_cast<int>(st->cardLayouts.size()) ||
        st->entries[foundIdx].tags.empty()) {
        st->tagPopoverEntryId = 0;
        return;
    }

    const float d = st->dpi;
    const auto& cl = st->cardLayouts[foundIdx];
    const auto& tags = st->entries[foundIdx].tags;
    const size_t startIdx = cl.firstTagTruncated ? 0 : cl.tagChips.size();
    const bool showPopAdd = (tags.size() < kMaxTagsPerImage);
    if (startIdx >= tags.size() && !showPopAdd) {
        st->tagPopoverEntryId = 0;
        return;
    }

    const float pad = 8.0f * d;
    const float chipH = 22.0f * d;
    const float gapX = 5.0f * d;
    const float gapY = 5.0f * d;
    const float maxPopW = std::min(220.0f * d, (st->cardBox.right - st->cardBox.left) - 24.0f * d);
    const float maxInnerW = maxPopW - pad * 2.0f;

    struct RelChip { std::wstring label; float x, y, w; };
    std::vector<RelChip> rels;
    float cx = 0.0f, cy = 0.0f, maxUsedW = 0.0f;
    for (size_t ti = startIdx; ti < tags.size(); ++ti) {
        const auto& t = tags[ti];
        float cw = std::clamp(measureSingleLineW(st->fmtSmall.Get(), t) + 12.0f * d, 26.0f * d, maxInnerW);
        if (cx > 0.0f && cx + cw > maxInnerW) {
            cx = 0.0f;
            cy += chipH + gapY;
        }
        rels.push_back(RelChip{ t, cx, cy, cw });
        cx += cw;
        maxUsedW = std::max(maxUsedW, cx);
        cx += gapX;
    }
    float addW = chipH;
    float addRelX = cx, addRelY = cy;
    if (showPopAdd) {
        if (cx > 0.0f && cx + addW > maxInnerW) {
            cx = 0.0f;
            cy += chipH + gapY;
        }
        addRelX = cx;
        addRelY = cy;
        maxUsedW = std::max(maxUsedW, cx + addW);
    }
    const float popW = std::clamp(maxUsedW + pad * 2.0f, 52.0f * d, maxPopW);
    const float popH = pad * 2.0f + cy + chipH;

    // 默认紧贴 >> 按钮下方（优先右对齐到卡片右侧或 >> 右边缘），空间不足则自动翻到上方，左右夹在 cardBox 内
    const D2D1_RECT_F anchor = (cl.rcMoreTag.right > cl.rcMoreTag.left) ? cl.rcMoreTag : cl.footer;
    float preferX = (cl.rcMoreTag.right > cl.rcMoreTag.left) ? (cl.rcMoreTag.right - popW) : cl.card.left;
    float px = std::clamp(preferX, st->cardBox.left + 10.0f * d, st->cardBox.right - 10.0f * d - popW);
    float py = anchor.bottom + 5.0f * d;
    if (py + popH > st->cardBox.bottom - 10.0f * d) {
        py = std::max(st->cardBox.top + 10.0f * d, anchor.top - 5.0f * d - popH);
    }
    st->rcTagPopover = D2D1::RectF(px, py, px + popW, py + popH);
    for (const auto& r : rels) {
        st->tagPopoverChips.push_back(TagChip{
            r.label, D2D1::RectF(px + pad + r.x, py + pad + r.y, px + pad + r.x + r.w, py + pad + r.y + chipH)
        });
    }
    st->rcTagPopoverAdd = showPopAdd
        ? D2D1::RectF(px + pad + addRelX, py + pad + addRelY,
                      px + pad + addRelX + addW, py + pad + addRelY + chipH)
        : D2D1::RectF();
}

void computeLayout(SettingsWinState* st) {
    if (!st) return;
    ensureCachedFormats(st);
    const float d = st->dpi;
    const float W = static_cast<float>(st->winW);
    const float H = static_cast<float>(st->winH);

    const float sideW = 166.0f * d;
    const float pad = 12.0f * d;

    float ny = 74.0f * d;
    float nh = 34.0f * d;
    for (int i = 0; i < 5; ++i) {
        st->navRects[i] = D2D1::RectF(pad, ny, sideW - pad, ny + nh);
        ny += nh + 5.0f * d;
    }

    st->cardBox = D2D1::RectF(sideW, pad, std::max(sideW + 240.0f * d, W - pad), std::max(pad + 200.0f * d, H - pad));
    const float innerL = st->cardBox.left + 18.0f * d;
    const float innerR = st->cardBox.right - 18.0f * d;
    const float innerT = st->cardBox.top + 16.0f * d;
    const float innerB = st->cardBox.bottom - 14.0f * d;

    // Page 3: 关于（底部 GitHub 按钮热点）
    {
        float btnH = 40.0f * d;
        float btnW = std::min(430.0f * d, innerR - innerL);
        st->rcAboutGithub = D2D1::RectF(innerL, innerB - btnH - 6.0f * d, innerL + btnW, innerB - 6.0f * d);
    }

    // Page 0: 常规（1. 开机自启动  2. 截图自动保存到收藏夹  3. 智能选区  4. OCR/翻译结果显示方式  5. 界面语言放最下面）
    {
        float y = innerT + 34.0f * d;
        float rowH = 56.0f * d;
        float rowGap = 8.0f * d;
        float swW = 40.0f * d, swH = 22.0f * d;
        st->rcAutoSwitch = D2D1::RectF(innerR - 14.0f * d - swW, y + (rowH - swH) * 0.5f,
                                       innerR - 14.0f * d, y + (rowH + swH) * 0.5f);
        y += rowH + rowGap;
        st->rcAutoSaveSwitch = D2D1::RectF(innerR - 14.0f * d - swW, y + (rowH - swH) * 0.5f,
                                           innerR - 14.0f * d, y + (rowH + swH) * 0.5f);
        y += rowH + rowGap;
        st->rcSmartSelSwitch = D2D1::RectF(innerR - 14.0f * d - swW, y + (rowH - swH) * 0.5f,
                                           innerR - 14.0f * d, y + (rowH + swH) * 0.5f);
        y += rowH + rowGap;
        float segW = 168.0f * d, segH = 30.0f * d, segPad = 3.0f * d;
        st->rcOcrModeBar = D2D1::RectF(innerR - 14.0f * d - segW, y + (rowH - segH) * 0.5f,
                                       innerR - 14.0f * d, y + (rowH + segH) * 0.5f);
        float halfSegW = (segW - segPad * 2.0f - 2.0f * d) * 0.5f;
        st->rcOcrModePanel = D2D1::RectF(st->rcOcrModeBar.left + segPad, st->rcOcrModeBar.top + segPad,
                                         st->rcOcrModeBar.left + segPad + halfSegW, st->rcOcrModeBar.bottom - segPad);
        st->rcOcrModeOverlay = D2D1::RectF(st->rcOcrModePanel.right + 2.0f * d, st->rcOcrModeBar.top + segPad,
                                           st->rcOcrModeBar.right - segPad, st->rcOcrModeBar.bottom - segPad);
        y += rowH + rowGap;
        float cbW = 168.0f * d, cbH = 30.0f * d;
        st->rcLangCombo = D2D1::RectF(innerR - 14.0f * d - cbW, y + (rowH - cbH) * 0.5f,
                                      innerR - 14.0f * d, y + (rowH + cbH) * 0.5f);

        // 自绘圆角语言下拉列表布局（与 rcLangCombo 严格等宽对齐）
        const float dropPad = 4.0f * d;
        const float itemH = 24.0f * d;
        const float sepH = 5.0f * d;
        const float dropH = dropPad * 2.0f + itemH * static_cast<float>(LG_COUNT + 1) + sepH;
        float dropY = st->rcLangCombo.bottom + 4.0f * d;
        if (dropY + dropH > st->cardBox.bottom - 8.0f * d) {
            dropY = std::max(st->cardBox.top + 8.0f * d, st->rcLangCombo.top - 4.0f * d - dropH);
        }
        st->rcLangDropBox = D2D1::RectF(st->rcLangCombo.left, dropY, st->rcLangCombo.right, dropY + dropH);
        float iy = dropY + dropPad;
        for (int i = 0; i < LG_COUNT + 1; ++i) {
            st->rcLangItems[i] = D2D1::RectF(st->rcLangDropBox.left + 4.0f * d, iy,
                                             st->rcLangDropBox.right - 4.0f * d, iy + itemH);
            iy += itemH;
            if (i == 0) iy += sepH;
        }
    }

    // Page 1: 快捷键（6 行热键 + 恢复默认，超出内容区自动启用右侧垂直滚动条）
    {
        const float vpT = innerT + 34.0f * d;
        const float vpB = innerB;
        const float rowH = 64.0f * d;
        const float rowGap = 10.0f * d;
        const float resetAllH = 30.0f * d;
        const float contentH = 2.0f * d + rowH * 6.0f + rowGap * 5.0f + 14.0f * d + resetAllH + 6.0f * d;
        const float viewH = std::max(60.0f * d, vpB - vpT);
        const float hkMaxScroll = std::max(0.0f, contentH - viewH);
        const bool needScroll = (hkMaxScroll > 1.0f);
        st->hkCardRight = needScroll ? (innerR - 12.0f * d) : innerR;
        st->rcHkViewport = D2D1::RectF(innerL, vpT, st->hkCardRight, vpB);

        float scrollOff = 0.0f;
        if (st->page == SettingsPage::Hotkeys) {
            st->maxScrollY = hkMaxScroll;
            st->scrollY = std::clamp(st->scrollY, 0.0f, st->maxScrollY);
            scrollOff = st->scrollY;
            st->rcScrollTrack = D2D1::RectF(innerR - 5.0f * d, vpT, innerR, vpB);
            if (needScroll && contentH > 1.0f) {
                float thumbLen = std::max(26.0f * d, viewH * (viewH / contentH));
                float ratio = st->scrollY / st->maxScrollY;
                float ty = vpT + (viewH - thumbLen) * ratio;
                st->rcScrollThumb = D2D1::RectF(st->rcScrollTrack.left, ty, st->rcScrollTrack.right, ty + thumbLen);
            } else {
                st->rcScrollThumb = {};
            }
        }

        float y = vpT + 2.0f * d - scrollOff;
        float rstW = 54.0f * d, boxW = 168.0f * d, ctlH = 30.0f * d;
        auto layoutHkRow = [&](D2D1_RECT_F& rcBox, D2D1_RECT_F& rcRst) {
            rcRst = D2D1::RectF(st->hkCardRight - 14.0f * d - rstW, y + (rowH - ctlH) * 0.5f,
                                st->hkCardRight - 14.0f * d, y + (rowH + ctlH) * 0.5f);
            rcBox = D2D1::RectF(rcRst.left - 8.0f * d - boxW, y + (rowH - ctlH) * 0.5f,
                                rcRst.left - 8.0f * d, y + (rowH + ctlH) * 0.5f);
            y += rowH + rowGap;
        };

        layoutHkRow(st->rcHkCapBox, st->rcHkCapReset);
        layoutHkRow(st->rcHkCanBox, st->rcHkCanReset);
        layoutHkRow(st->rcHkRecBox, st->rcHkRecReset);
        layoutHkRow(st->rcHkPassBox, st->rcHkPassReset);
        layoutHkRow(st->rcHkPinClipBox, st->rcHkPinClipReset);
        layoutHkRow(st->rcHkColBox, st->rcHkColReset);

        y += 4.0f * d;
        st->rcHkResetAll = D2D1::RectF(innerL, y, innerL + 168.0f * d, y + resetAllH);
    }

    // Page 2: 翻译（引擎 4 选 1 + 在线接口配置 + 自定义多行提示词 + 测试连接）
    {
        const float provCardT = innerT + 30.0f * d;
        const float provCardH = 88.0f * d;
        const float segL = innerL + 14.0f * d;
        const float segR = innerR - 14.0f * d;
        const float segGap = 8.0f * d;
        const float segW = std::max(60.0f * d, (segR - segL - segGap * 3.0f) / 4.0f);
        const float segT = provCardT + 48.0f * d;
        const float segB = segT + 28.0f * d;
        for (int i = 0; i < 4; ++i) {
            float x0 = segL + i * (segW + segGap);
            st->rcTransProvBtns[i] = D2D1::RectF(x0, segT, x0 + segW, segB);
        }

        const float cfgCardT = provCardT + provCardH + 8.0f * d;
        const float lblW = 78.0f * d;
        const float editL = innerL + 14.0f * d + lblW;
        const float editR = innerR - 14.0f * d;
        const float rowH = 28.0f * d;
        const float rowGap = 8.0f * d;
        float ry = cfgCardT + 10.0f * d;
        st->rcTransUrlBox = D2D1::RectF(editL, ry, editR, ry + rowH);
        ry += rowH + rowGap;
        st->rcTransModelBox = D2D1::RectF(editL, ry, editR, ry + rowH);
        ry += rowH + rowGap;
        st->rcTransKeyBox = D2D1::RectF(editL, ry, editR, ry + rowH);

        const float cfgCardB = st->rcTransKeyBox.bottom + 10.0f * d;
        const float promptCardT = cfgCardB + 8.0f * d;
        const float actH = 30.0f * d;
        const float actT = std::max(promptCardT + 86.0f * d, innerB - actH - 2.0f * d);
        const float promptCardB = actT - 8.0f * d;

        const float rstW = 98.0f * d;
        st->rcTransResetPrompt = D2D1::RectF(innerR - 12.0f * d - rstW, promptCardT + 6.0f * d,
                                             innerR - 12.0f * d, promptCardT + 26.0f * d);
        st->rcTransPromptBox = D2D1::RectF(innerL + 12.0f * d, promptCardT + 30.0f * d,
                                           innerR - 12.0f * d, std::max(promptCardT + 72.0f * d, promptCardB - 8.0f * d));

        st->rcTransTestBtn = D2D1::RectF(innerL, actT, innerL + 104.0f * d, actT + actH);
        st->rcTransTestMsg = D2D1::RectF(st->rcTransTestBtn.right + 10.0f * d, actT, innerR, actT + actH);
    }

    // Page 2: 截图收藏夹（方案 A：顶部固定单行 32px + 溢出收进 >> 下拉 + 达上限隐藏 +）
    {
        float topY = innerT;
        float pillH = 26.0f * d;
        float barPad = 3.0f * d;
        float barH = pillH + barPad * 2.0f;
        float fltS = 30.0f * d;
        st->rcFilterBtn = D2D1::RectF(innerR - fltS, topY + (barH - fltS) * 0.5f,
                                      innerR, topY + (barH + fltS) * 0.5f);

        st->groupPills.clear();
        st->overflowGroupIdxs.clear();
        float maxBarR = st->rcFilterBtn.left - 10.0f * d;
        float maxInnerW = std::max(80.0f * d, (maxBarR - innerL) - barPad * 2.0f);
        float maxPillW = std::min(118.0f * d, maxInnerW);
        float gapX = 3.0f * d;
        float py0 = topY + barPad;
        float py1 = py0 + pillH;

        const bool showAdd = (st->settings.customGroups.size() < kMaxCustomGroups);
        const float addW = showAdd ? (26.0f * d) : 0.0f;
        const float moreW = 26.0f * d;
        const std::wstring allLbl = tr(StrId::TabAll);
        const float allW = std::clamp(measureSingleLineW(st->fmtBodyBold.Get(), allLbl) + 20.0f * d, 44.0f * d, maxPillW);

        const int nCustom = static_cast<int>(st->settings.customGroups.size());
        std::vector<float> customW(static_cast<size_t>(nCustom), 0.0f);
        float totalAllW = allW;
        int activeCustomIdx = -1;
        for (int i = 0; i < nCustom; ++i) {
            float tw = measureSingleLineW(st->fmtBodyBold.Get(), st->settings.customGroups[i]);
            customW[static_cast<size_t>(i)] = std::clamp(tw + 20.0f * d, 44.0f * d, maxPillW);
            totalAllW += gapX + customW[static_cast<size_t>(i)];
            if (st->activeGroupKind == 3 &&
                _wcsicmp(st->settings.customGroups[i].c_str(), st->activeCustomGroup.c_str()) == 0) {
                activeCustomIdx = i;
            }
        }
        if (showAdd) totalAllW += gapX + addW;

        std::vector<int> visibleIdxs;
        if (totalAllW <= maxInnerW + 0.5f) {
            for (int i = 0; i < nCustom; ++i) visibleIdxs.push_back(i);
        } else {
            // 超出单行：预留末尾 [>>] 与可选 [+] 空间；若当前选中分组在溢出区，自动拉入单行可见区以便查看与右键管理
            float tailW = gapX + moreW + (showAdd ? (gapX + addW) : 0.0f);
            float budget = std::max(0.0f, maxInnerW - allW - tailW);
            float used = 0.0f;
            bool activeIncluded = false;
            for (int i = 0; i < nCustom; ++i) {
                float need = gapX + customW[static_cast<size_t>(i)];
                if (used + need <= budget + 0.5f) {
                    visibleIdxs.push_back(i);
                    used += need;
                    if (i == activeCustomIdx) activeIncluded = true;
                } else {
                    st->overflowGroupIdxs.push_back(i);
                }
            }
            if (activeCustomIdx >= 0 && !activeIncluded) {
                float actNeed = gapX + customW[static_cast<size_t>(activeCustomIdx)];
                if (actNeed <= budget + 0.5f) {
                    while (!visibleIdxs.empty() && used + actNeed > budget + 0.5f) {
                        int popped = visibleIdxs.back();
                        visibleIdxs.pop_back();
                        used -= (gapX + customW[static_cast<size_t>(popped)]);
                        st->overflowGroupIdxs.insert(st->overflowGroupIdxs.begin(), popped);
                    }
                    visibleIdxs.push_back(activeCustomIdx);
                    st->overflowGroupIdxs.erase(
                        std::remove(st->overflowGroupIdxs.begin(), st->overflowGroupIdxs.end(), activeCustomIdx),
                        st->overflowGroupIdxs.end());
                }
            }
        }

        float px = innerL + barPad;
        st->groupPills.push_back(GroupPill{ 0, -1, allLbl, D2D1::RectF(px, py0, px + allW, py1) });
        px += allW + gapX;
        for (int idx : visibleIdxs) {
            float pw = customW[static_cast<size_t>(idx)];
            st->groupPills.push_back(GroupPill{ 3, idx, st->settings.customGroups[idx], D2D1::RectF(px, py0, px + pw, py1) });
            px += pw + gapX;
        }
        if (!st->overflowGroupIdxs.empty()) {
            st->groupPills.push_back(GroupPill{ 5, -1, L">>", D2D1::RectF(px, py0, px + moreW, py1) });
            px += moreW + gapX;
        }
        if (showAdd) {
            st->groupPills.push_back(GroupPill{ 4, -1, L"+", D2D1::RectF(px, py0, px + addW, py1) });
            px += addW + gapX;
        }
        float barRight = std::min(maxBarR, (px - gapX) + barPad);
        st->rcGroupBar = D2D1::RectF(innerL, topY, barRight, topY + barH);

        // 可选筛选条（点击漏斗展开：时间范围 + 搜索框）
        float gridT = topY + barH + 12.0f * d;
        if (st->filterBarOpen) {
            float fy = topY + barH + 8.0f * d;
            float fh = 28.0f * d;
            float tx = innerL;
            const StrId tIds[4] = { StrId::TabAll, StrId::TabToday, StrId::Tab7Days, StrId::Tab30Days };
            for (int i = 0; i < 4; ++i) {
                float pw = std::max(48.0f * d, measureSingleLineW(st->fmtSmall.Get(), tr(tIds[i])) + 18.0f * d);
                st->rcTimePills[i] = D2D1::RectF(tx, fy, tx + pw, fy + fh);
                tx += pw + 6.0f * d;
            }
            float sL = std::max(tx + 8.0f * d, innerR - 210.0f * d);
            st->rcSearchBox = D2D1::RectF(sL, fy, innerR, fy + fh);
            st->rcSearchClear = D2D1::RectF(st->rcSearchBox.right - 22.0f * d, fy + 3.0f * d,
                                            st->rcSearchBox.right - 3.0f * d, fy + fh - 3.0f * d);
            gridT = fy + fh + 10.0f * d;
        } else {
            for (int i = 0; i < 4; ++i) st->rcTimePills[i] = {};
            st->rcSearchBox = {};
            st->rcSearchClear = {};
        }

        // 底部栏（参考 SnowAir 图：打开目录 + 红色实心清空按钮 + 右侧计数）
        float footerH = 30.0f * d;
        float footerY = innerB - footerH;
        float openW = std::max(84.0f * d, measureSingleLineW(st->fmtBody.Get(), tr(StrId::BtnOpenDir)) + 24.0f * d);
        float clrW  = std::max(84.0f * d, measureSingleLineW(st->fmtBody.Get(), tr(StrId::BtnClearAll)) + 24.0f * d);
        st->rcOpenDir  = D2D1::RectF(innerL, footerY, innerL + openW, footerY + footerH);
        st->rcClearAll = D2D1::RectF(st->rcOpenDir.right + 10.0f * d, footerY,
                                     st->rcOpenDir.right + 10.0f * d + clrW, footerY + footerH);

        float gridB = footerY - 10.0f * d;
        st->rcGridViewport = D2D1::RectF(innerL, gridT, innerR - 9.0f * d, std::max(gridT + 60.0f * d, gridB));
        st->rcScrollTrack = D2D1::RectF(innerR - 5.0f * d, gridT, innerR, st->rcGridViewport.bottom);

        // 3 列 SnowAir 卡片网格（上：时间·尺寸 | 中：浅灰圆角缩略图 | 下：标签 + 分组 + `+`）
        constexpr int kCols = 3;
        const float gap = 10.0f * d;
        const float availW = std::max(120.0f, st->rcGridViewport.right - st->rcGridViewport.left);
        const float cellW = (availW - gap * (kCols - 1)) / kCols;
        const float headH = 26.0f * d;
        const float thumbH = std::round(cellW * 0.50f);
        const float footH = 30.0f * d;
        const float cellH = headH + thumbH + footH;

        int rows = (static_cast<int>(st->entries.size()) + kCols - 1) / kCols;
        float contentH = rows > 0 ? (rows * cellH + (rows - 1) * gap) : 0.0f;
        float viewH = st->rcGridViewport.bottom - st->rcGridViewport.top;
        if (st->page == SettingsPage::Collection) {
            st->maxScrollY = std::max(0.0f, contentH - viewH);
            st->scrollY = std::clamp(st->scrollY, 0.0f, st->maxScrollY);

            if (st->maxScrollY > 1.0f && contentH > 1.0f) {
                float thumbLen = std::max(26.0f * d, viewH * (viewH / contentH));
                float ratio = st->scrollY / st->maxScrollY;
                float ty = gridT + (viewH - thumbLen) * ratio;
                st->rcScrollThumb = D2D1::RectF(st->rcScrollTrack.left, ty, st->rcScrollTrack.right, ty + thumbLen);
            } else {
                st->rcScrollThumb = {};
            }
        }

        st->cardLayouts.clear();
        st->cardLayouts.reserve(st->entries.size());
        for (int i = 0; i < static_cast<int>(st->entries.size()); ++i) {
            int r = i / kCols;
            int c = i % kCols;
            float x0 = st->rcGridViewport.left + c * (cellW + gap);
            float y0 = gridT + r * (cellH + gap) - st->scrollY;
            const auto& e = st->entries[i];

            CardLayout cl;
            cl.entryIdx = i;
            cl.card   = D2D1::RectF(x0, y0, x0 + cellW, y0 + cellH);
            cl.header = D2D1::RectF(x0 + 8.0f * d, y0 + 2.0f * d, x0 + cellW - 8.0f * d, y0 + headH);
            cl.thumb  = D2D1::RectF(x0 + 8.0f * d, y0 + headH, x0 + cellW - 8.0f * d, y0 + headH + thumbH);
            cl.footer = D2D1::RectF(x0 + 8.0f * d, cl.thumb.bottom, x0 + cellW - 8.0f * d, cl.card.bottom);

            // 底部标签行：未设自定义标签显示 [截图] + [+]；有自定义标签且全部放得下时显示全部标签 (+ [+])；放不下时只显示 [标签...] + [>>]（不显示 +）
            float fx = cl.footer.left;
            float fy0 = cl.footer.top + 6.0f * d;
            float fy1 = cl.footer.bottom - 6.0f * d;
            float addS = fy1 - fy0;
            const float chipGap = 3.0f * d;
            const float tagMoreW = 19.0f * d;
            const bool canAddTag = (e.tags.size() < kMaxTagsPerImage);
            float maxTagRWithAdd = canAddTag ? (cl.footer.right - addS - chipGap) : cl.footer.right;
            cl.rcMoreTag = {};
            cl.rcAddTag = {};

            if (e.tags.empty()) {
                std::wstring srcTagLbl = (e.tag == L"长截图") ? tr(StrId::GroupLongShots) : tr(StrId::GroupShots);
                float tagW = std::max(30.0f * d, measureSingleLineW(st->fmtSmall.Get(), srcTagLbl) + 8.0f * d);
                cl.rcSourceTag = D2D1::RectF(fx, fy0, std::min(maxTagRWithAdd, fx + tagW), fy1);
                fx = cl.rcSourceTag.right + chipGap;
                cl.rcAddTag = D2D1::RectF(fx, fy0, fx + addS, fy1);
            } else {
                cl.rcSourceTag = {};
                // 先判断是否能全部按完整宽度放进单行
                float testX = fx;
                bool allFit = true;
                std::vector<float> idealWidths;
                idealWidths.reserve(e.tags.size());
                for (size_t ti = 0; ti < e.tags.size(); ++ti) {
                    float iw = std::max(22.0f * d, measureSingleLineW(st->fmtSmall.Get(), e.tags[ti]) + 7.0f * d);
                    idealWidths.push_back(iw);
                    if (testX + iw > maxTagRWithAdd + 0.5f) allFit = false;
                    testX += iw + chipGap;
                }

                if (allFit) {
                    for (size_t ti = 0; ti < e.tags.size(); ++ti) {
                        float iw = idealWidths[ti];
                        cl.tagChips.push_back(TagChip{ e.tags[ti], D2D1::RectF(fx, fy0, fx + iw, fy1) });
                        fx += iw + chipGap;
                    }
                    if (canAddTag) {
                        cl.rcAddTag = D2D1::RectF(fx, fy0, fx + addS, fy1);
                    }
                } else {
                    // 放不下全部标签：只预留末尾 [>>]（不显示 +），省出空间尽量多放完整标签，其余折叠进 >>
                    float maxWithMoreR = std::max(fx + 22.0f * d, cl.footer.right - tagMoreW - chipGap);
                    for (size_t ti = 0; ti < e.tags.size(); ++ti) {
                        float iw = idealWidths[ti];
                        if (fx + iw <= maxWithMoreR + 0.5f) {
                            cl.tagChips.push_back(TagChip{ e.tags[ti], D2D1::RectF(fx, fy0, fx + iw, fy1) });
                            fx += iw + chipGap;
                        } else {
                            // 若连第一个标签都比可用宽还宽，则至少按剩余宽截断显示第 1 个，后面仍跟 >>
                            if (cl.tagChips.empty()) {
                                float w0 = std::max(22.0f * d, maxWithMoreR - fx);
                                cl.tagChips.push_back(TagChip{ e.tags[ti], D2D1::RectF(fx, fy0, fx + w0, fy1) });
                                cl.firstTagTruncated = true;
                                fx += w0 + chipGap;
                            }
                            break;
                        }
                    }
                    if (cl.firstTagTruncated || cl.tagChips.size() < e.tags.size()) {
                        cl.rcMoreTag = D2D1::RectF(fx, fy0, fx + tagMoreW, fy1);
                    }
                }
            }

            // 悬停时缩略图底部居中的 4 颗操作按钮（复制 / 贴图 / 分组 / 删除）
            const float bgap = 4.0f * d;
            const float tw = cl.thumb.right - cl.thumb.left;
            const float bw = std::clamp((tw - 10.0f * d - bgap * 3.0f) * 0.25f, 28.0f * d, 40.0f * d);
            const float bh = 22.0f * d;
            const float totalBw = bw * 4.0f + bgap * 3.0f;
            float bx = cl.thumb.left + (tw - totalBw) * 0.5f;
            float by = cl.thumb.bottom - bh - 6.0f * d;
            cl.btnCopy  = D2D1::RectF(bx, by, bx + bw, by + bh); bx += bw + bgap;
            cl.btnPin   = D2D1::RectF(bx, by, bx + bw, by + bh); bx += bw + bgap;
            cl.btnGroup = D2D1::RectF(bx, by, bx + bw, by + bh); bx += bw + bgap;
            cl.btnDel   = D2D1::RectF(bx, by, bx + bw, by + bh);
            st->cardLayouts.push_back(cl);
        }
    }

    computeTagModalLayout(st);
    computeTagPopoverLayout(st);
    updateSearchControlPlacement(st);
}

ID2D1Bitmap* getOrLoadThumb(SettingsWinState* st, uint64_t id) {
    if (!st || !st->rt) return nullptr;
    auto it = st->thumbCache.find(id);
    if (it != st->thumbCache.end()) return it->second.Get();

    if (st->thumbCache.size() >= 96) st->thumbCache.clear();

    ImageBuffer img;
    std::wstring path = HistoryStore::instance().thumbPathOf(id);
    if (!loadImageFromFile(path, img) || img.empty()) {
        path = HistoryStore::instance().imagePathOf(id);
        if (!loadImageFromFile(path, img) || img.empty()) {
            st->thumbCache[id] = nullptr;
            return nullptr;
        }
    }
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    ComPtr<ID2D1Bitmap> bmp;
    if (SUCCEEDED(st->rt->CreateBitmap(D2D1::SizeU(img.width, img.height),
                                       img.pixels.data(), static_cast<UINT32>(img.stride()), bp, &bmp))) {
        st->thumbCache[id] = bmp;
        return bmp.Get();
    }
    st->thumbCache[id] = nullptr;
    return nullptr;
}

void renderSettingsWindow(SettingsWinState* st) {
    if (!st || !st->hwnd || !gfx().init()) return;
    ensureCachedFormats(st);
    if (!st->rt) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
        D2D1_HWND_RENDER_TARGET_PROPERTIES hprops = D2D1::HwndRenderTargetProperties(
            st->hwnd, D2D1::SizeU(static_cast<UINT32>(std::max(1, st->winW)),
                                  static_cast<UINT32>(std::max(1, st->winH))));
        if (FAILED(gfx().d2d->CreateHwndRenderTarget(props, hprops, &st->rt))) return;
        st->rt->SetDpi(96.0f, 96.0f); // 严格 1:1 物理像素，杜绝高 DPI 二次放大和鼠标错位！
        st->dynBrush.Reset();
    }

    auto* rt = st->rt.Get();
    const float d = st->dpi;
    rt->BeginDraw();
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->Clear(colorFromRGB(kColCanvas));

    // 1. 左侧品牌区
    {
        float lx = 14.0f * d, ly = 16.0f * d, ls = 32.0f * d;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(lx, ly, lx + ls, ly + ls), 8.0f * d, 8.0f * d),
                                 setBrush(st, kColAccent));
        auto* whiteBr = setBrush(st, 0xFFFFFF);
        float p = 7.5f * d, seg = 5.2f * d;
        rt->DrawLine(D2D1::Point2F(lx + p, ly + p), D2D1::Point2F(lx + p + seg, ly + p), whiteBr, 1.8f * d);
        rt->DrawLine(D2D1::Point2F(lx + p, ly + p), D2D1::Point2F(lx + p, ly + p + seg), whiteBr, 1.8f * d);
        rt->DrawLine(D2D1::Point2F(lx + ls - p, ly + p), D2D1::Point2F(lx + ls - p - seg, ly + p), whiteBr, 1.8f * d);
        rt->DrawLine(D2D1::Point2F(lx + ls - p, ly + p), D2D1::Point2F(lx + ls - p, ly + p + seg), whiteBr, 1.8f * d);
        rt->DrawLine(D2D1::Point2F(lx + p, ly + ls - p), D2D1::Point2F(lx + p + seg, ly + ls - p), whiteBr, 1.8f * d);
        rt->DrawLine(D2D1::Point2F(lx + p, ly + ls - p), D2D1::Point2F(lx + p, ly + ls - p - seg), whiteBr, 1.8f * d);
        rt->DrawLine(D2D1::Point2F(lx + ls - p, ly + ls - p), D2D1::Point2F(lx + ls - p - seg, ly + ls - p), whiteBr, 1.8f * d);
        rt->DrawLine(D2D1::Point2F(lx + ls - p, ly + ls - p), D2D1::Point2F(lx + ls - p, ly + ls - p - seg), whiteBr, 1.8f * d);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(lx + ls * 0.5f, ly + ls * 0.5f), 2.1f * d, 2.1f * d), whiteBr);

        drawTextFast(st, st->fmtHead.Get(), tr(StrId::AppName),
                     D2D1::RectF(lx + ls + 9.0f * d, ly, 158.0f * d, ly + 17.0f * d), kColTextPrimary);
        drawTextFast(st, st->fmtSmall.Get(), tr(StrId::SettingsCenter),
                     D2D1::RectF(lx + ls + 9.0f * d, ly + 17.0f * d, 158.0f * d, ly + 32.0f * d), kColTextSecond);
    }

    // 2. 左侧 5 个导航项（常规 / 快捷键 / 翻译 / 收藏夹 / 关于）
    const StrId navIds[5] = { StrId::NavGeneral, StrId::NavHotkeys, StrId::NavTranslate, StrId::NavCollection, StrId::NavAbout };
    for (int i = 0; i < 5; ++i) {
        bool sel = (static_cast<int>(st->page) == i);
        bool hov = (st->hoverNav == i);
        if (sel) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->navRects[i], 7.0f * d, 7.0f * d), setBrush(st, kColNavSel));
        } else if (hov) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->navRects[i], 7.0f * d, 7.0f * d), setBrush(st, kColNavHover));
        }
        D2D1_RECT_F trc = st->navRects[i];
        trc.left += 12.0f * d;
        trc.right -= 8.0f * d;
        drawTextFast(st, sel ? st->fmtBodyBold.Get() : st->fmtBody.Get(), tr(navIds[i]), trc,
                     sel ? kColTextPrimary : kColTextSecond);
    }

    drawTextFast(st, st->fmtSmall.Get(), L"v1.5",
                 D2D1::RectF(16.0f * d, st->winH - 28.0f * d, 150.0f * d, st->winH - 10.0f * d), kColTextMuted);

    // 3. 右侧白底卡片容器
    rt->FillRoundedRectangle(D2D1::RoundedRect(st->cardBox, 11.0f * d, 11.0f * d), setBrush(st, kColCard));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(st->cardBox, 11.0f * d, 11.0f * d), setBrush(st, kColBorder), 1.0f * d);

    const float innerL = st->cardBox.left + 18.0f * d;
    const float innerR = st->cardBox.right - 18.0f * d;
    const float innerT = st->cardBox.top + 16.0f * d;

    // ==================== Page 0: 常规 ====================
    if (st->page == SettingsPage::General) {
        drawTextFast(st, st->fmtTitle.Get(), tr(StrId::SecGeneral),
                     D2D1::RectF(innerL, innerT, innerR, innerT + 24.0f * d), kColTextPrimary);

        auto drawRow = [&](float y, float h, const wchar_t* title, const wchar_t* desc) {
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(innerL, y, innerR, y + h), 9.0f * d, 9.0f * d),
                                     setBrush(st, kColBorder), 1.0f * d);
            drawTextFast(st, st->fmtHead.Get(), title,
                         D2D1::RectF(innerL + 14.0f * d, y + 8.0f * d, innerR - 196.0f * d, y + 28.0f * d), kColTextPrimary);
            drawTextFast(st, st->fmtSmall.Get(), desc,
                         D2D1::RectF(innerL + 14.0f * d, y + 29.0f * d, innerR - 196.0f * d, y + 48.0f * d), kColTextSecond);
        };

        auto drawToggle = [&](const D2D1_RECT_F& r, bool on) {
            float rad = (r.bottom - r.top) * 0.5f;
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad),
                                     setBrush(st, on ? kColAccent : kColSwitchOff));
            float kr = rad - 2.6f * d;
            float kx = on ? (r.right - rad) : (r.left + rad);
            float ky = (r.top + r.bottom) * 0.5f;
            rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, ky), kr, kr), setBrush(st, 0xFFFFFF));
        };

        float y = innerT + 34.0f * d;
        float rowH = 56.0f * d;
        float rowGap = 8.0f * d;
        drawRow(y, rowH, tr(StrId::OptAutoStart), tr(StrId::OptAutoStartDesc));
        drawToggle(st->rcAutoSwitch, st->autoStart);

        y += rowH + rowGap;
        drawRow(y, rowH, tr(StrId::OptAutoSaveCollection), tr(StrId::OptAutoSaveCollectionDesc));
        drawToggle(st->rcAutoSaveSwitch, st->settings.autoSaveCollection);

        y += rowH + rowGap;
        drawRow(y, rowH, tr(StrId::OptSmartSelection), tr(StrId::OptSmartSelectionDesc));
        drawToggle(st->rcSmartSelSwitch, st->settings.smartSelection);

        y += rowH + rowGap;
        drawRow(y, rowH, tr(StrId::OptOcrDisplayMode), tr(StrId::OptOcrDisplayModeDesc));
        {
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcOcrModeBar, 7.0f * d, 7.0f * d), setBrush(st, kColPillBar));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcOcrModeBar, 7.0f * d, 7.0f * d), setBrush(st, kColBorder), 1.0f * d);
            const bool isOv = st->settings.ocrOverlayMode;
            // 左侧：侧边面板
            if (!isOv) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcOcrModePanel, 5.0f * d, 5.0f * d), setBrush(st, kColAccent));
            } else if (st->hoverGeneral == 3) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcOcrModePanel, 5.0f * d, 5.0f * d), setBrush(st, 0xE5E7EB));
            }
            drawTextFast(st, !isOv ? st->fmtSmallBold.Get() : st->fmtSmall.Get(), tr(StrId::OcrModePanel),
                         st->rcOcrModePanel, !isOv ? 0xFFFFFF : kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
            // 右侧：原图覆盖（默认）
            if (isOv) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcOcrModeOverlay, 5.0f * d, 5.0f * d), setBrush(st, kColAccent));
            } else if (st->hoverGeneral == 4) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcOcrModeOverlay, 5.0f * d, 5.0f * d), setBrush(st, 0xE5E7EB));
            }
            drawTextFast(st, isOv ? st->fmtSmallBold.Get() : st->fmtSmall.Get(), tr(StrId::OcrModeOverlay),
                         st->rcOcrModeOverlay, isOv ? 0xFFFFFF : kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        y += rowH + rowGap;
        drawRow(y, rowH, tr(StrId::OptLanguage), tr(StrId::OptLanguageDesc));

        // 语言下拉按钮
        {
            const auto& r = st->rcLangCombo;
            bool hov = (st->hoverGeneral == 1) || st->langDropdownOpen;
            rt->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f * d, 6.0f * d),
                                     setBrush(st, st->langDropdownOpen ? 0xFFFFFF : (hov ? 0xF8FAFC : 0xFFFFFF)));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(r, 6.0f * d, 6.0f * d),
                                     setBrush(st, hov ? kColAccent : 0xCBD5E1),
                                     st->langDropdownOpen ? 1.4f * d : 1.0f * d);
            std::wstring curLbl;
            if (langChoice() == LG_AUTO) {
                wchar_t buf[128]{};
                swprintf_s(buf, tr(StrId::LangAutoFmt), langName(langSystem()));
                curLbl = buf;
            } else {
                curLbl = langName(langChoice());
            }
            drawTextFast(st, st->fmtBody.Get(), curLbl,
                         D2D1::RectF(r.left + 10.0f * d, r.top, r.right - 22.0f * d, r.bottom), kColTextPrimary);
            float ax = r.right - 12.0f * d;
            float ay = (r.top + r.bottom) * 0.5f;
            auto* arrBr = setBrush(st, st->langDropdownOpen ? kColAccent : kColTextSecond);
            if (st->langDropdownOpen) {
                rt->DrawLine(D2D1::Point2F(ax - 3.2f * d, ay + 1.7f * d), D2D1::Point2F(ax, ay - 1.7f * d), arrBr, 1.4f * d);
                rt->DrawLine(D2D1::Point2F(ax, ay - 1.7f * d), D2D1::Point2F(ax + 3.2f * d, ay + 1.7f * d), arrBr, 1.4f * d);
            } else {
                rt->DrawLine(D2D1::Point2F(ax - 3.2f * d, ay - 1.5f * d), D2D1::Point2F(ax, ay + 1.9f * d), arrBr, 1.4f * d);
                rt->DrawLine(D2D1::Point2F(ax, ay + 1.9f * d), D2D1::Point2F(ax + 3.2f * d, ay - 1.5f * d), arrBr, 1.4f * d);
            }
        }

        // 自绘圆角白色语言下拉菜单（与设置界面视觉 100% 统一）
        if (st->langDropdownOpen) {
            D2D1_RECT_F sh = st->rcLangDropBox;
            sh.left -= 1.0f * d; sh.top += 2.0f * d; sh.right += 1.0f * d; sh.bottom += 5.0f * d;
            rt->FillRoundedRectangle(D2D1::RoundedRect(sh, 9.0f * d, 9.0f * d), setBrush(st, 0x000000, 0.10f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcLangDropBox, 8.0f * d, 8.0f * d), setBrush(st, kColCard));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcLangDropBox, 8.0f * d, 8.0f * d), setBrush(st, kColBorder), 1.0f * d);

            const int curChoice = langChoice();
            for (int i = 0; i < LG_COUNT + 1; ++i) {
                const auto& ir = st->rcLangItems[i];
                bool sel = (i == 0) ? (curChoice == LG_AUTO) : (curChoice == i - 1);
                bool hov = (st->hoverLangItem == i);
                if (sel) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(ir, 5.0f * d, 5.0f * d), setBrush(st, kColAccentBg));
                } else if (hov) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(ir, 5.0f * d, 5.0f * d), setBrush(st, 0xF3F4F6));
                }

                std::wstring lbl;
                if (i == 0) {
                    wchar_t autoBuf[128]{};
                    swprintf_s(autoBuf, tr(StrId::LangAutoFmt), langName(langSystem()));
                    lbl = autoBuf;
                } else {
                    lbl = langName(i - 1);
                }
                drawTextFast(st, sel ? st->fmtBodyBold.Get() : st->fmtBody.Get(), lbl,
                             D2D1::RectF(ir.left + 8.0f * d, ir.top, ir.right - 22.0f * d, ir.bottom),
                             sel ? kColAccent : kColTextPrimary);
                if (sel) {
                    // 右侧干净矢量对勾
                    float cx = ir.right - 12.0f * d;
                    float cy = (ir.top + ir.bottom) * 0.5f;
                    auto* ckBr = setBrush(st, kColAccent);
                    rt->DrawLine(D2D1::Point2F(cx - 3.6f * d, cy + 0.2f * d), D2D1::Point2F(cx - 1.0f * d, cy + 2.8f * d), ckBr, 1.6f * d);
                    rt->DrawLine(D2D1::Point2F(cx - 1.0f * d, cy + 2.8f * d), D2D1::Point2F(cx + 3.8f * d, cy - 2.6f * d), ckBr, 1.6f * d);
                }
                if (i == 0) {
                    float sy = ir.bottom + 2.5f * d;
                    rt->DrawLine(D2D1::Point2F(st->rcLangDropBox.left + 8.0f * d, sy),
                                 D2D1::Point2F(st->rcLangDropBox.right - 8.0f * d, sy),
                                 setBrush(st, 0xF1F5F9), 1.0f * d);
                }
            }
        }
    }

    // ==================== Page 1: 快捷键 ====================
    else if (st->page == SettingsPage::Hotkeys) {
        drawTextFast(st, st->fmtTitle.Get(), tr(StrId::SecHotkeys),
                     D2D1::RectF(innerL, innerT, innerR, innerT + 24.0f * d), kColTextPrimary);

        auto drawHkRow = [&](int slot, float y, float h, const wchar_t* title, const wchar_t* desc,
                             const HotkeySpec& hk, bool ok, const D2D1_RECT_F& rcBox, const D2D1_RECT_F& rcRst) {
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(innerL, y, st->hkCardRight, y + h), 9.0f * d, 9.0f * d),
                                     setBrush(st, kColBorder), 1.0f * d);
            drawTextFast(st, st->fmtHead.Get(), title,
                         D2D1::RectF(innerL + 14.0f * d, y + 10.0f * d, rcBox.left - 74.0f * d, y + 30.0f * d), kColTextPrimary);
            // 系统保留 / 通用常用键：行内替换描述为对应提示并变色（橙 0xD97706 / 红 kColDanger）
            const int cls = (st->rejectedSlot == slot) ? 2 : hotkeyReservedClass(hk);
            const wchar_t* descTxt = (cls == 2) ? tr(StrId::HkReserved)
                                   : (cls == 1) ? tr(StrId::HkCommonWarn)
                                                : desc;
            const uint32_t descCol = (cls == 2) ? kColDanger
                                   : (cls == 1) ? 0xD97706u
                                                : kColTextSecond;
            drawTextFast(st, st->fmtSmall.Get(), descTxt,
                         D2D1::RectF(innerL + 14.0f * d, y + 34.0f * d, rcBox.left - 10.0f * d, y + 52.0f * d), descCol);

            if (cls == 0 && !hk.empty() && st->recordingSlot != slot) {
                uint32_t stCol = ok ? kColSuccess : kColDanger;
                float dx = rcBox.left - 62.0f * d, dy = y + 20.0f * d;
                rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dx, dy), 3.2f * d, 3.2f * d), setBrush(st, stCol));
                drawTextFast(st, st->fmtSmall.Get(), ok ? tr(StrId::HkActive) : tr(StrId::HkConflict),
                             D2D1::RectF(dx + 6.0f * d, y + 11.0f * d, rcBox.left - 6.0f * d, y + 29.0f * d), stCol);
            }

            bool rec = (st->recordingSlot == slot);
            bool hovBox = (st->hoverHotkey == slot * 2);
            rt->FillRoundedRectangle(D2D1::RoundedRect(rcBox, 6.0f * d, 6.0f * d),
                                     setBrush(st, rec ? kColAccentBg : (hovBox ? 0xF8FAFC : 0xF9FAFB)));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rcBox, 6.0f * d, 6.0f * d),
                                     setBrush(st, rec ? kColAccent : (hovBox ? kColBorderHover : 0xCBD5E1)),
                                     rec ? 1.6f * d : 1.0f * d);

            std::wstring keyText;
            if (rec) {
                keyText = st->recPeak.empty() ? std::wstring(tr(StrId::HkPressKey))
                                              : (formatHotkey(st->recPeak) + L" + ...");
            } else {
                keyText = hk.empty() ? std::wstring(tr(StrId::HkNone)) : formatHotkey(hk);
            }
            drawTextFast(st, (!hk.empty() || rec) ? st->fmtBodyBold.Get() : st->fmtBody.Get(), keyText, rcBox,
                         rec ? kColAccent : (hk.empty() ? kColTextSecond : kColTextPrimary),
                         DWRITE_TEXT_ALIGNMENT_CENTER);

            bool hovRst = (st->hoverHotkey == slot * 2 + 1);
            rt->FillRoundedRectangle(D2D1::RoundedRect(rcRst, 6.0f * d, 6.0f * d),
                                     setBrush(st, hovRst ? 0xF1F5F9 : 0xFFFFFF));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rcRst, 6.0f * d, 6.0f * d), setBrush(st, 0xCBD5E1), 1.0f * d);
            drawTextFast(st, st->fmtSmall.Get(), tr(StrId::BtnReset), rcRst, kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);
        };

        rt->PushAxisAlignedClip(st->rcHkViewport, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        float y = st->rcHkViewport.top + 2.0f * d - st->scrollY;
        float rowH = 64.0f * d;
        drawHkRow(0, y, rowH, tr(StrId::OptHkCapture), tr(StrId::OptHkCaptureDesc),
                  st->settings.hkCapture, st->capHkOk, st->rcHkCapBox, st->rcHkCapReset);
        y += rowH + 10.0f * d;
        drawHkRow(1, y, rowH, tr(StrId::OptHkCanvas), tr(StrId::OptHkCanvasDesc),
                  st->settings.hkCanvas, st->canHkOk, st->rcHkCanBox, st->rcHkCanReset);
        y += rowH + 10.0f * d;
        drawHkRow(3, y, rowH, tr(StrId::OptHkRecord), tr(StrId::OptHkRecordDesc),
                  st->settings.hkRecord, st->recHkOk, st->rcHkRecBox, st->rcHkRecReset);
        y += rowH + 10.0f * d;
        drawHkRow(2, y, rowH, tr(StrId::OptHkCanvasPass), tr(StrId::OptHkCanvasPassDesc),
                  st->settings.hkCanvasPass, true, st->rcHkPassBox, st->rcHkPassReset);
        y += rowH + 10.0f * d;
        drawHkRow(4, y, rowH, tr(StrId::OptHkPinClipboard), tr(StrId::OptHkPinClipboardDesc),
                  st->settings.hkPinClipboard, st->pinClipHkOk, st->rcHkPinClipBox, st->rcHkPinClipReset);
        y += rowH + 10.0f * d;
        drawHkRow(5, y, rowH, tr(StrId::OptHkCollection), tr(StrId::OptHkCollectionDesc),
                  st->settings.hkCollection, st->colHkOk, st->rcHkColBox, st->rcHkColReset);

        bool hovAll = (st->hoverHotkey == 12);
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcHkResetAll, 6.0f * d, 6.0f * d),
                                 setBrush(st, hovAll ? 0xF1F5F9 : 0xFFFFFF));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcHkResetAll, 6.0f * d, 6.0f * d), setBrush(st, 0xCBD5E1), 1.0f * d);
        drawTextFast(st, st->fmtBody.Get(), tr(StrId::BtnResetAll), st->rcHkResetAll, kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
        rt->PopAxisAlignedClip();

        if (st->maxScrollY > 1.0f && st->rcScrollThumb.bottom > st->rcScrollThumb.top) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcScrollTrack, 2.5f * d, 2.5f * d), setBrush(st, 0xF1F5F9));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcScrollThumb, 2.5f * d, 2.5f * d),
                                     setBrush(st, st->draggingScroll ? 0x94A3B8 : 0xCBD5E1));
        }
    }

    // ==================== Page 2: 翻译 ====================
    else if (st->page == SettingsPage::Translate) {
        drawTextFast(st, st->fmtTitle.Get(), tr(StrId::SecTranslate),
                     D2D1::RectF(innerL, innerT, innerR, innerT + 22.0f * d), kColTextPrimary);

        const float provCardT = innerT + 30.0f * d;
        const float provCardH = 88.0f * d;
        D2D1_RECT_F rcProvCard = D2D1::RectF(innerL, provCardT, innerR, provCardT + provCardH);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(rcProvCard, 9.0f * d, 9.0f * d), setBrush(st, kColBorder), 1.0f * d);
        drawTextFast(st, st->fmtHead.Get(), tr(StrId::OptTransProvider),
                     D2D1::RectF(innerL + 14.0f * d, provCardT + 8.0f * d, innerR - 14.0f * d, provCardT + 25.0f * d), kColTextPrimary);
        drawTextFast(st, st->fmtSmall.Get(), tr(StrId::OptTransProviderDesc),
                     D2D1::RectF(innerL + 14.0f * d, provCardT + 25.0f * d, innerR - 14.0f * d, provCardT + 42.0f * d), kColTextSecond);

        const StrId provIds[4] = {
            StrId::TransProvOffline, StrId::TransProvBilibili, StrId::TransProvDoubao, StrId::TransProvCustom
        };
        for (int i = 0; i < 4; ++i) {
            bool active = (st->settings.translateProvider == i);
            bool hov = (st->hoverTransProv == i);
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTransProvBtns[i], 7.0f * d, 7.0f * d),
                                     setBrush(st, active ? kColAccentBg : (hov ? 0xF1F5F9 : 0xF9FAFB)));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcTransProvBtns[i], 7.0f * d, 7.0f * d),
                                     setBrush(st, active ? kColAccent : (hov ? kColBorderHover : 0xCBD5E1)),
                                     active ? 1.5f * d : 1.0f * d);
            drawTextFast(st, active ? st->fmtBodyBold.Get() : st->fmtBody.Get(), tr(provIds[i]),
                         st->rcTransProvBtns[i], active ? kColAccent : kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        const float cfgCardT = provCardT + provCardH + 8.0f * d;
        if (st->settings.translateProvider == TranslateOffline) {
            D2D1_RECT_F rcNote = D2D1::RectF(innerL, cfgCardT, innerR, cfgCardT + 82.0f * d);
            rt->FillRoundedRectangle(D2D1::RoundedRect(rcNote, 9.0f * d, 9.0f * d), setBrush(st, 0xF8FAFC));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rcNote, 9.0f * d, 9.0f * d), setBrush(st, kColBorder), 1.0f * d);
            if (st->fmtSmall) {
                st->fmtSmall->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
                D2D1_RECT_F trc = D2D1::RectF(rcNote.left + 14.0f * d, rcNote.top + 12.0f * d,
                                              rcNote.right - 14.0f * d, rcNote.bottom - 12.0f * d);
                const wchar_t* note = tr(StrId::TransOfflineNote);
                rt->DrawTextW(note, static_cast<UINT32>(wcslen(note)), st->fmtSmall.Get(), trc, setBrush(st, kColTextSecond));
                st->fmtSmall->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        } else {
            const float cfgCardB = st->rcTransKeyBox.bottom + 10.0f * d;
            D2D1_RECT_F rcCfg = D2D1::RectF(innerL, cfgCardT, innerR, cfgCardB);
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rcCfg, 9.0f * d, 9.0f * d), setBrush(st, kColBorder), 1.0f * d);

            auto drawFieldRow = [&](const wchar_t* label, const D2D1_RECT_F& box) {
                drawTextFast(st, st->fmtBodyBold.Get(), label,
                             D2D1::RectF(innerL + 14.0f * d, box.top, box.left - 8.0f * d, box.bottom), kColTextPrimary);
                rt->FillRoundedRectangle(D2D1::RoundedRect(box, 6.0f * d, 6.0f * d), setBrush(st, 0xFFFFFF));
                rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 6.0f * d, 6.0f * d), setBrush(st, 0xCBD5E1), 1.0f * d);
            };
            drawFieldRow(tr(StrId::OptTransUrl), st->rcTransUrlBox);
            drawFieldRow(tr(StrId::OptTransModel), st->rcTransModelBox);
            drawFieldRow(tr(StrId::OptTransKey), st->rcTransKeyBox);

            // 自定义提示词卡片（内含多行可滚动文本框 + 恢复默认提示词按钮）
            const float promptCardT = cfgCardB + 8.0f * d;
            const float promptCardB = st->rcTransPromptBox.bottom + 8.0f * d;
            D2D1_RECT_F rcPromptCard = D2D1::RectF(innerL, promptCardT, innerR, promptCardB);
            rt->DrawRoundedRectangle(D2D1::RoundedRect(rcPromptCard, 9.0f * d, 9.0f * d), setBrush(st, kColBorder), 1.0f * d);
            drawTextFast(st, st->fmtSmallBold.Get(), tr(StrId::OptTransPrompt),
                         D2D1::RectF(innerL + 12.0f * d, promptCardT + 6.0f * d, st->rcTransResetPrompt.left - 8.0f * d, promptCardT + 26.0f * d),
                         kColTextPrimary);
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTransResetPrompt, 5.0f * d, 5.0f * d),
                                     setBrush(st, st->hoverTransResetPrompt ? 0xF1F5F9 : 0xFFFFFF));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcTransResetPrompt, 5.0f * d, 5.0f * d),
                                     setBrush(st, 0xCBD5E1), 1.0f * d);
            drawTextFast(st, st->fmtSmall.Get(), tr(StrId::BtnResetPrompt), st->rcTransResetPrompt,
                         kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTransPromptBox, 6.0f * d, 6.0f * d), setBrush(st, 0xFFFFFF));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcTransPromptBox, 6.0f * d, 6.0f * d), setBrush(st, 0xCBD5E1), 1.0f * d);

            // 测试连接按钮 + 结果提示
            const bool hovTest = st->hoverTransTest && !st->transTesting;
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTransTestBtn, 7.0f * d, 7.0f * d),
                                     setBrush(st, hovTest ? kColAccentBg : 0xFFFFFF));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcTransTestBtn, 7.0f * d, 7.0f * d),
                                     setBrush(st, st->transTesting ? 0xCBD5E1 : kColAccent), 1.2f * d);
            drawTextFast(st, st->fmtBodyBold.Get(), tr(StrId::BtnTestConnect), st->rcTransTestBtn,
                         st->transTesting ? kColTextMuted : kColAccent, DWRITE_TEXT_ALIGNMENT_CENTER);

            if (st->transTesting) {
                drawTextFast(st, st->fmtSmall.Get(), tr(StrId::TransTesting), st->rcTransTestMsg, kColTextSecond);
            } else if (!st->transTestMsg.empty()) {
                drawTextFast(st, st->fmtSmall.Get(), st->transTestMsg, st->rcTransTestMsg,
                             st->transTestOk ? kColSuccess : kColDanger);
            }
        }
    }

    // ==================== Page 2: 截图收藏夹（SnowAir 风格 + 自定义分组） ====================
    else if (st->page == SettingsPage::Collection) {
        // 顶部浅灰胶囊底座 + 分组胶囊
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcGroupBar, 8.0f * d, 8.0f * d), setBrush(st, kColPillBar));
        for (int i = 0; i < static_cast<int>(st->groupPills.size()); ++i) {
            const auto& gp = st->groupPills[i];
            bool active = (gp.kind == st->activeGroupKind) &&
                          (gp.kind != 3 || _wcsicmp(gp.label.c_str(), st->activeCustomGroup.c_str()) == 0);
            bool hov = (st->hoverGroupPill == i);
            if (active) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(gp.rc, 6.0f * d, 6.0f * d), setBrush(st, kColPillActive));
            } else if (hov) {
                rt->FillRoundedRectangle(D2D1::RoundedRect(gp.rc, 6.0f * d, 6.0f * d), setBrush(st, 0xE5E7EB));
            }
            D2D1_RECT_F trc = (gp.kind == 4 || gp.kind == 5)
                ? gp.rc
                : D2D1::RectF(gp.rc.left + 6.0f * d, gp.rc.top, gp.rc.right - 6.0f * d, gp.rc.bottom);
            drawTextFast(st, (active || gp.kind == 5) ? st->fmtBodyBold.Get() : st->fmtBody.Get(), gp.label, trc,
                         active ? 0xFFFFFF : ((gp.kind == 4 || gp.kind == 5) ? kColTextSecond : kColTextPrimary),
                         DWRITE_TEXT_ALIGNMENT_CENTER);
        }

        // 右上角漏斗筛选按钮（参考 SnowAir）
        {
            bool fltActive = st->filterBarOpen || st->timeFilter != 0 || !st->searchQuery.empty();
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcFilterBtn, 7.0f * d, 7.0f * d),
                                     setBrush(st, fltActive ? kColAccentBg : (st->hoverFilterBtn ? 0xF3F4F6 : 0xFFFFFF)));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcFilterBtn, 7.0f * d, 7.0f * d),
                                     setBrush(st, fltActive ? kColAccent : kColBorder), 1.0f * d);
            // 绘制干净矢量漏斗图标
            float cx = (st->rcFilterBtn.left + st->rcFilterBtn.right) * 0.5f;
            float cy = (st->rcFilterBtn.top + st->rcFilterBtn.bottom) * 0.5f;
            auto* fbr = setBrush(st, fltActive ? kColAccent : kColTextSecond);
            rt->DrawLine(D2D1::Point2F(cx - 5.5f * d, cy - 4.5f * d), D2D1::Point2F(cx + 5.5f * d, cy - 4.5f * d), fbr, 1.4f * d);
            rt->DrawLine(D2D1::Point2F(cx - 5.5f * d, cy - 4.5f * d), D2D1::Point2F(cx - 1.5f * d, cy + 0.5f * d), fbr, 1.4f * d);
            rt->DrawLine(D2D1::Point2F(cx + 5.5f * d, cy - 4.5f * d), D2D1::Point2F(cx + 1.5f * d, cy + 0.5f * d), fbr, 1.4f * d);
            rt->DrawLine(D2D1::Point2F(cx - 1.5f * d, cy + 0.5f * d), D2D1::Point2F(cx - 1.5f * d, cy + 5.0f * d), fbr, 1.4f * d);
            rt->DrawLine(D2D1::Point2F(cx + 1.5f * d, cy + 0.5f * d), D2D1::Point2F(cx + 1.5f * d, cy + 3.8f * d), fbr, 1.4f * d);
        }

        // 展开态筛选条（时间范围 + 搜索框）
        if (st->filterBarOpen) {
            const StrId tIds[4] = { StrId::TabAll, StrId::TabToday, StrId::Tab7Days, StrId::Tab30Days };
            for (int i = 0; i < 4; ++i) {
                bool on = (st->timeFilter == i);
                bool hov = (st->hoverTimePill == i);
                rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTimePills[i], 6.0f * d, 6.0f * d),
                                         setBrush(st, on ? kColAccent : (hov ? 0xE5E7EB : 0xF3F4F6)));
                drawTextFast(st, on ? st->fmtSmallBold.Get() : st->fmtSmall.Get(), tr(tIds[i]), st->rcTimePills[i],
                             on ? 0xFFFFFF : kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcSearchBox, 6.0f * d, 6.0f * d), setBrush(st, kColCard));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcSearchBox, 6.0f * d, 6.0f * d), setBrush(st, kColBorder), 1.0f * d);
            if (!st->searchQuery.empty()) {
                drawTextFast(st, st->fmtBodyBold.Get(), L"×", st->rcSearchClear,
                             st->hoverSearchClear ? kColTextPrimary : kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 3 列卡片网格裁剪区
        rt->PushAxisAlignedClip(st->rcGridViewport, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        if (st->entries.empty()) {
            bool hasFilter = (st->activeGroupKind != 0 || st->timeFilter != 0 || !st->searchQuery.empty());
            drawTextFast(st, st->fmtBody.Get(),
                         tr(hasFilter ? StrId::CollectionNoMatch : StrId::CollectionEmpty),
                         st->rcGridViewport, kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);
        } else {
            for (const auto& cl : st->cardLayouts) {
                if (cl.card.bottom < st->rcGridViewport.top - 16.0f ||
                    cl.card.top > st->rcGridViewport.bottom + 16.0f) {
                    continue;
                }
                const auto& e = st->entries[cl.entryIdx];
                bool isHovCard = (st->hoverCardIdx == cl.entryIdx);

                // 白卡底 + 浅灰圆角缩略图画布（复刻 SnowAir 图 2）
                rt->FillRoundedRectangle(D2D1::RoundedRect(cl.card, 8.0f * d, 8.0f * d), setBrush(st, kColCard));
                rt->FillRoundedRectangle(D2D1::RoundedRect(cl.thumb, 6.0f * d, 6.0f * d), setBrush(st, kColThumbBg));

                // 顶部：时间 · 宽×高（若已归入分组则在右侧淡淡显示分组名）
                std::wstring shortTime = e.timeStr.size() >= 16 ? e.timeStr.substr(11, 5) : e.timeStr;
                std::wstring headerStr = shortTime + L" · " + std::to_wstring(e.width) + L"×" + std::to_wstring(e.height);
                if (e.group.empty()) {
                    drawTextFast(st, st->fmtSmall.Get(), headerStr, cl.header, kColTextSecond);
                } else {
                    float gw = std::min(58.0f * d, measureSingleLineW(st->fmtSmall.Get(), e.group) + 6.0f * d);
                    drawTextFast(st, st->fmtSmall.Get(), headerStr,
                                 D2D1::RectF(cl.header.left, cl.header.top, cl.header.right - gw, cl.header.bottom),
                                 kColTextSecond);
                    drawTextFast(st, st->fmtSmall.Get(), e.group,
                                 D2D1::RectF(cl.header.right - gw, cl.header.top, cl.header.right, cl.header.bottom),
                                 kColAccent, DWRITE_TEXT_ALIGNMENT_TRAILING);
                }

                // 中部缩略图居中等比显示
                if (ID2D1Bitmap* bmp = getOrLoadThumb(st, e.id)) {
                    auto sz = bmp->GetSize();
                    if (sz.width > 0 && sz.height > 0) {
                        float padImg = 3.0f * d;
                        float aw = std::max(1.0f, (cl.thumb.right - cl.thumb.left) - padImg * 2.0f);
                        float ah = std::max(1.0f, (cl.thumb.bottom - cl.thumb.top) - padImg * 2.0f);
                        float sc = std::min(aw / sz.width, ah / sz.height);
                        float dw = sz.width * sc, dh = sz.height * sc;
                        float dx = cl.thumb.left + (cl.thumb.right - cl.thumb.left - dw) * 0.5f;
                        float dy = cl.thumb.top + (cl.thumb.bottom - cl.thumb.top - dh) * 0.5f;
                        rt->DrawBitmap(bmp, D2D1::RectF(dx, dy, dx + dw, dy + dh),
                                       1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    }
                }

                // 悬停时缩略图底部浮出 4 颗操作按钮（复制 / 贴图 / 分组 / 删除）
                if (isHovCard && !st->tagModalOpen) {
                    auto drawAct = [&](const D2D1_RECT_F& r, const wchar_t* lbl, int actIdx, bool danger) {
                        bool h = (st->hoverCardAct == actIdx);
                        uint32_t bgCol = h ? (danger ? kColDanger : kColAccent) : 0x171717;
                        rt->FillRoundedRectangle(D2D1::RoundedRect(r, 4.5f * d, 4.5f * d),
                                                 setBrush(st, bgCol, h ? 0.96f : 0.80f));
                        drawTextFast(st, st->fmtSmallBold.Get(), lbl, r, 0xFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
                    };
                    drawAct(cl.btnCopy,  tr(StrId::ActCopy),   0, false);
                    drawAct(cl.btnPin,   tr(StrId::ActPin),    1, false);
                    drawAct(cl.btnGroup, tr(StrId::ActGroup),  2, false);
                    drawAct(cl.btnDel,   tr(StrId::ActDelete), 3, true);
                }

                // 复制成功绿色轻提示
                if (st->copyToastId == e.id) {
                    float tw = 68.0f * d, th = 24.0f * d;
                    float cx = (cl.thumb.left + cl.thumb.right) * 0.5f;
                    float cy = (cl.thumb.top + cl.thumb.bottom) * 0.5f;
                    D2D1_RECT_F trc = D2D1::RectF(cx - tw * 0.5f, cy - th * 0.5f, cx + tw * 0.5f, cy + th * 0.5f);
                    rt->FillRoundedRectangle(D2D1::RoundedRect(trc, 12.0f * d, 12.0f * d), setBrush(st, kColSuccess, 0.94f));
                    drawTextFast(st, st->fmtSmallBold.Get(), tr(StrId::CopiedToast), trc, 0xFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
                }

                // 底部纯标签行（与 SnowAir 图 100% 一致：点击标签或 + 都弹出「自定义标签」弹窗）
                {
                    if (cl.rcSourceTag.right > cl.rcSourceTag.left) {
                        std::wstring srcTagLbl = (e.tag == L"长截图") ? tr(StrId::GroupLongShots) : tr(StrId::GroupShots);
                        bool hovSrc = (isHovCard && st->hoverCardAct == 4 && st->hoverCardTagIdx == -3);
                        rt->FillRoundedRectangle(D2D1::RoundedRect(cl.rcSourceTag, 4.0f * d, 4.0f * d),
                                                 setBrush(st, hovSrc ? 0xE5E7EB : 0xF3F4F6));
                        drawTextFast(st, st->fmtSmall.Get(), srcTagLbl, cl.rcSourceTag, kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                    for (int ti = 0; ti < static_cast<int>(cl.tagChips.size()); ++ti) {
                        const auto& chip = cl.tagChips[ti];
                        bool hovChip = (isHovCard && st->hoverCardAct == 4 && st->hoverCardTagIdx == ti);
                        rt->FillRoundedRectangle(D2D1::RoundedRect(chip.rc, 4.0f * d, 4.0f * d),
                                                 setBrush(st, hovChip ? 0xE5E7EB : 0xF3F4F6));
                        D2D1_RECT_F trc = D2D1::RectF(chip.rc.left + 2.0f * d, chip.rc.top,
                                                      chip.rc.right - 2.0f * d, chip.rc.bottom);
                        drawTextFast(st, st->fmtSmall.Get(), chip.label, trc, kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                    if (cl.rcMoreTag.right > cl.rcMoreTag.left) {
                        bool openPop = (st->tagPopoverEntryId == e.id);
                        bool hovMore = (isHovCard && st->hoverCardAct == 4 && st->hoverCardTagIdx == -4);
                        rt->FillRoundedRectangle(D2D1::RoundedRect(cl.rcMoreTag, 4.0f * d, 4.0f * d),
                                                 setBrush(st, openPop ? kColAccentBg : (hovMore ? 0xE5E7EB : 0xF3F4F6)));
                        drawTextFast(st, st->fmtSmallBold.Get(), L">>", cl.rcMoreTag,
                                     openPop ? kColAccent : kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                    if (cl.rcAddTag.right > cl.rcAddTag.left) {
                        bool hovAdd = (isHovCard && st->hoverCardAct == 4 && st->hoverCardTagIdx == -2);
                        rt->FillRoundedRectangle(D2D1::RoundedRect(cl.rcAddTag, 4.0f * d, 4.0f * d),
                                                 setBrush(st, hovAdd ? 0xE5E7EB : 0xF3F4F6));
                        drawTextFast(st, st->fmtSmall.Get(), L"+", cl.rcAddTag, kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);
                    }
                }

                rt->DrawRoundedRectangle(D2D1::RoundedRect(cl.card, 8.0f * d, 8.0f * d),
                                         setBrush(st, isHovCard ? kColBorderHover : kColBorder),
                                         isHovCard ? 1.2f * d : 1.0f * d);
            }
        }
        rt->PopAxisAlignedClip();

        // 细圆角滚动条
        if (st->rcScrollThumb.bottom > st->rcScrollThumb.top) {
            float r = (st->rcScrollThumb.right - st->rcScrollThumb.left) * 0.5f;
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcScrollThumb, r, r),
                                     setBrush(st, st->draggingScroll ? 0x64748B : 0xCBD5E1));
        }

        // 底部栏（复刻 SnowAir 图 2：白底描边「打开目录」+ 红底白字「清空收藏夹」+ 右侧计数）
        {
            bool hOpen = (st->hoverFooterBtn == 0);
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcOpenDir, 7.0f * d, 7.0f * d),
                                     setBrush(st, hOpen ? 0xF3F4F6 : 0xFFFFFF));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcOpenDir, 7.0f * d, 7.0f * d),
                                     setBrush(st, kColBorder), 1.0f * d);
            drawTextFast(st, st->fmtBody.Get(), tr(StrId::BtnOpenDir), st->rcOpenDir,
                         kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);

            bool hClr = (st->hoverFooterBtn == 1);
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcClearAll, 7.0f * d, 7.0f * d),
                                     setBrush(st, hClr ? kColDangerHover : kColDanger));
            drawTextFast(st, st->fmtBodyBold.Get(), tr(StrId::BtnClearAll), st->rcClearAll,
                         0xFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);

            wchar_t cntBuf[64]{};
            swprintf_s(cntBuf, tr(StrId::CountFmt), st->entries.size());
            drawTextFast(st, st->fmtSmall.Get(), cntBuf,
                         D2D1::RectF(st->rcClearAll.right + 10.0f * d, st->rcOpenDir.top, innerR, st->rcOpenDir.bottom),
                         kColTextSecond, DWRITE_TEXT_ALIGNMENT_TRAILING);
        }

        // 点击 >> 展开的卡片全部标签轻量浮层
        if (st->tagPopoverEntryId != 0 && !st->tagModalOpen && st->rcTagPopover.right > st->rcTagPopover.left) {
            D2D1_RECT_F sh = st->rcTagPopover;
            sh.left -= 1.0f * d; sh.top += 2.0f * d; sh.right += 1.0f * d; sh.bottom += 4.0f * d;
            rt->FillRoundedRectangle(D2D1::RoundedRect(sh, 10.0f * d, 10.0f * d), setBrush(st, 0x000000, 0.12f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTagPopover, 9.0f * d, 9.0f * d), setBrush(st, kColCard));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcTagPopover, 9.0f * d, 9.0f * d), setBrush(st, kColBorderHover), 1.0f * d);

            for (int ti = 0; ti < static_cast<int>(st->tagPopoverChips.size()); ++ti) {
                const auto& chip = st->tagPopoverChips[ti];
                bool hov = (st->hoverTagPopoverIdx == ti);
                rt->FillRoundedRectangle(D2D1::RoundedRect(chip.rc, 4.5f * d, 4.5f * d),
                                         setBrush(st, hov ? 0xE5E7EB : 0xF3F4F6));
                D2D1_RECT_F trc = D2D1::RectF(chip.rc.left + 4.0f * d, chip.rc.top,
                                              chip.rc.right - 4.0f * d, chip.rc.bottom);
                drawTextFast(st, st->fmtSmall.Get(), chip.label, trc, kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            if (st->rcTagPopoverAdd.right > st->rcTagPopoverAdd.left) {
                bool hovPopAdd = (st->hoverTagPopoverIdx == -2);
                rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTagPopoverAdd, 4.5f * d, 4.5f * d),
                                         setBrush(st, hovPopAdd ? 0xE5E7EB : 0xF3F4F6));
                drawTextFast(st, st->fmtSmall.Get(), L"+", st->rcTagPopoverAdd, kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
        }

        // 通用 Direct2D 自绘圆角白色菜单（顶部分组 >> / 卡片分组下拉 / 分组右键）
        if (st->menuKind != InlineMenuKind::None && !st->tagModalOpen && st->rcMenuBox.right > st->rcMenuBox.left) {
            D2D1_RECT_F sh = st->rcMenuBox;
            sh.left -= 1.0f * d; sh.top += 2.0f * d; sh.right += 1.0f * d; sh.bottom += 5.0f * d;
            rt->FillRoundedRectangle(D2D1::RoundedRect(sh, 9.0f * d, 9.0f * d), setBrush(st, 0x000000, 0.11f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcMenuBox, 8.0f * d, 8.0f * d), setBrush(st, kColCard));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcMenuBox, 8.0f * d, 8.0f * d), setBrush(st, kColBorder), 1.0f * d);

            for (int mi = 0; mi < static_cast<int>(st->menuItems.size()); ++mi) {
                const auto& it = st->menuItems[mi];
                bool hov = (!it.disabled && st->hoverMenuIdx == mi);
                if (it.checked) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(it.rc, 5.0f * d, 5.0f * d), setBrush(st, kColAccentBg));
                } else if (hov) {
                    rt->FillRoundedRectangle(D2D1::RoundedRect(it.rc, 5.0f * d, 5.0f * d),
                                             setBrush(st, it.danger ? 0xFEE2E2 : 0xF3F4F6));
                }

                uint32_t txtCol = kColTextPrimary;
                if (it.disabled) txtCol = kColTextMuted;
                else if (it.checked) txtCol = kColAccent;
                else if (it.danger) txtCol = kColDanger;

                float padR = it.checked ? (24.0f * d) : (8.0f * d);
                drawTextFast(st, it.checked ? st->fmtBodyBold.Get() : st->fmtBody.Get(), it.label,
                             D2D1::RectF(it.rc.left + 8.0f * d, it.rc.top, it.rc.right - padR, it.rc.bottom),
                             txtCol);
                if (it.checked) {
                    float cx = it.rc.right - 12.0f * d;
                    float cy = (it.rc.top + it.rc.bottom) * 0.5f;
                    auto* ckBr = setBrush(st, kColAccent);
                    rt->DrawLine(D2D1::Point2F(cx - 3.6f * d, cy + 0.2f * d), D2D1::Point2F(cx - 1.0f * d, cy + 2.8f * d), ckBr, 1.6f * d);
                    rt->DrawLine(D2D1::Point2F(cx - 1.0f * d, cy + 2.8f * d), D2D1::Point2F(cx + 3.8f * d, cy - 2.6f * d), ckBr, 1.6f * d);
                }
                if (it.separatorAfter) {
                    float sy = it.rc.bottom + 3.0f * d;
                    rt->DrawLine(D2D1::Point2F(st->rcMenuBox.left + 8.0f * d, sy),
                                 D2D1::Point2F(st->rcMenuBox.right - 8.0f * d, sy),
                                 setBrush(st, 0xF1F5F9), 1.0f * d);
                }
            }
        }

        // 页内「自定义标签」模态弹窗（半透明暗色遮罩 + 白色圆角弹窗，1:1 复刻 SnowAir）
        if (st->tagModalOpen) {
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->cardBox, 11.0f * d, 11.0f * d),
                                     setBrush(st, 0x000000, 0.28f));
            // 柔和外影
            D2D1_RECT_F shadow = st->rcTagModalBox;
            shadow.left -= 2.0f * d; shadow.top += 2.0f * d; shadow.right += 2.0f * d; shadow.bottom += 6.0f * d;
            rt->FillRoundedRectangle(D2D1::RoundedRect(shadow, 15.0f * d, 15.0f * d),
                                     setBrush(st, 0x000000, 0.10f));
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTagModalBox, 14.0f * d, 14.0f * d),
                                     setBrush(st, kColCard));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcTagModalBox, 14.0f * d, 14.0f * d),
                                     setBrush(st, kColBorder), 1.0f * d);

            // 弹窗标题「自定义标签」+ 右侧实时计数 (X / 8)
            drawTextFast(st, st->fmtTitle.Get(), tr(StrId::TagDialogTitle),
                         D2D1::RectF(st->rcTagModalBox.left + 18.0f * d, st->rcTagModalBox.top + 16.0f * d,
                                     st->rcTagModalBox.right - 76.0f * d, st->rcTagModalBox.top + 42.0f * d),
                         kColTextPrimary);
            wchar_t tagCntBuf[32]{};
            swprintf_s(tagCntBuf, L"%zu / %zu", st->tagModalTags.size(), kMaxTagsPerImage);
            bool atTagLim = (st->tagModalTags.size() >= kMaxTagsPerImage);
            drawTextFast(st, st->fmtSmallBold.Get(), tagCntBuf,
                         D2D1::RectF(st->rcTagModalBox.right - 78.0f * d, st->rcTagModalBox.top + 18.0f * d,
                                     st->rcTagModalBox.right - 18.0f * d, st->rcTagModalBox.top + 40.0f * d),
                         atTagLim ? kColAccent : kColTextMuted, DWRITE_TEXT_ALIGNMENT_TRAILING);

            // 中部圆角标签输入容器
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTagModalInputBox, 8.0f * d, 8.0f * d),
                                     setBrush(st, kColCard));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcTagModalInputBox, 8.0f * d, 8.0f * d),
                                     setBrush(st, 0xD4D4D8), 1.0f * d);

            // 已添加的标签胶囊（悬停微红，点击即可移除）
            for (int ti = 0; ti < static_cast<int>(st->tagModalChips.size()); ++ti) {
                const auto& chip = st->tagModalChips[ti];
                bool hov = (st->hoverTagModalChip == ti);
                rt->FillRoundedRectangle(D2D1::RoundedRect(chip.rc, 5.0f * d, 5.0f * d),
                                         setBrush(st, hov ? 0xFEE2E2 : 0xF3F4F6));
                drawTextFast(st, st->fmtBody.Get(), chip.label, chip.rc,
                             hov ? kColDanger : kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
            }
            if (atTagLim && st->rcTagModalLimitHint.bottom > st->rcTagModalLimitHint.top) {
                drawTextFast(st, st->fmtSmall.Get(), tr(StrId::TagLimitHint),
                             st->rcTagModalLimitHint, kColTextSecond);
            }

            // 底部「取消」「确认」按钮
            bool hCan = (st->hoverTagModalBtn == 0);
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTagModalCancel, 8.0f * d, 8.0f * d),
                                     setBrush(st, hCan ? 0xF3F4F6 : 0xFFFFFF));
            rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcTagModalCancel, 8.0f * d, 8.0f * d),
                                     setBrush(st, kColBorder), 1.0f * d);
            drawTextFast(st, st->fmtBody.Get(), tr(StrId::BtnCancel), st->rcTagModalCancel,
                         kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);

            bool hOk = (st->hoverTagModalBtn == 1);
            rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcTagModalOk, 8.0f * d, 8.0f * d),
                                     setBrush(st, hOk ? 0x262626 : 0x171717));
            drawTextFast(st, st->fmtBodyBold.Get(), tr(StrId::BtnConfirm), st->rcTagModalOk,
                         0xFFFFFF, DWRITE_TEXT_ALIGNMENT_CENTER);
        }
    }
    // ==================== Page 3: 关于 ====================
    else if (st->page == SettingsPage::About) {
        drawTextFast(st, st->fmtTitle.Get(), tr(StrId::NavAbout),
                     D2D1::RectF(innerL, innerT, innerR, innerT + 24.0f * d), kColTextPrimary);

        float cardTop = innerT + 38.0f * d;
        float cardH = 196.0f * d;
        D2D1_RECT_F infoCard = D2D1::RectF(innerL, cardTop, innerR, cardTop + cardH);
        rt->FillRoundedRectangle(D2D1::RoundedRect(infoCard, 11.0f * d, 11.0f * d), setBrush(st, 0xFAFBFC));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(infoCard, 11.0f * d, 11.0f * d), setBrush(st, kColBorder), 1.0f * d);

        // 左侧品牌大图标（60×60 蓝白圆角取景框，与主图标视觉完全一致）
        float ix = infoCard.left + 24.0f * d;
        float iy = infoCard.top + 26.0f * d;
        float isz = 60.0f * d;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(ix, iy, ix + isz, iy + isz), 14.0f * d, 14.0f * d),
                                 setBrush(st, kColAccent));
        auto* whiteBr = setBrush(st, 0xFFFFFF);
        float ip = 14.0f * d, iseg = 10.0f * d, istroke = 3.2f * d;
        rt->DrawLine(D2D1::Point2F(ix + ip, iy + ip), D2D1::Point2F(ix + ip + iseg, iy + ip), whiteBr, istroke);
        rt->DrawLine(D2D1::Point2F(ix + ip, iy + ip), D2D1::Point2F(ix + ip, iy + ip + iseg), whiteBr, istroke);
        rt->DrawLine(D2D1::Point2F(ix + isz - ip, iy + ip), D2D1::Point2F(ix + isz - ip - iseg, iy + ip), whiteBr, istroke);
        rt->DrawLine(D2D1::Point2F(ix + isz - ip, iy + ip), D2D1::Point2F(ix + isz - ip, iy + ip + iseg), whiteBr, istroke);
        rt->DrawLine(D2D1::Point2F(ix + ip, iy + isz - ip), D2D1::Point2F(ix + ip + iseg, iy + isz - ip), whiteBr, istroke);
        rt->DrawLine(D2D1::Point2F(ix + ip, iy + isz - ip), D2D1::Point2F(ix + ip, iy + isz - ip - iseg), whiteBr, istroke);
        rt->DrawLine(D2D1::Point2F(ix + isz - ip, iy + isz - ip), D2D1::Point2F(ix + isz - ip - iseg, iy + isz - ip), whiteBr, istroke);
        rt->DrawLine(D2D1::Point2F(ix + isz - ip, iy + isz - ip), D2D1::Point2F(ix + isz - ip, iy + isz - ip - iseg), whiteBr, istroke);
        rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ix + isz * 0.5f, iy + isz * 0.5f), 4.0f * d, 4.0f * d), whiteBr);

        // 右侧 QQ 群二维码（EXE 内嵌资源，解码一次后缓存）
        constexpr float kQrSize = 100.0f;
        float qrTop = infoCard.top + 26.0f * d;
        float qrRight = infoCard.right - 24.0f * d;
        float qrLeft = qrRight - kQrSize * d;
        D2D1_RECT_F qrRect = D2D1::RectF(qrLeft, qrTop, qrRight, qrTop + kQrSize * d);
        if (!st->qqLoadTried) {
            st->qqLoadTried = true;
            ImageBuffer qrImg;
            if (loadImageFromPngResource(200 /*IDR_QQ_GROUP_PNG，见 res/app.rc*/, qrImg) && !qrImg.empty()) {
                // WIC 输出为直通 Alpha，D2D 位图要求预乘：原地预乘一次，边缘过渡才自然
                for (size_t i = 0; i + 3 < qrImg.pixels.size(); i += 4) {
                    const uint32_t a = qrImg.pixels[i + 3];
                    if (a == 255) continue;
                    qrImg.pixels[i + 0] = static_cast<uint8_t>(qrImg.pixels[i + 0] * a / 255);
                    qrImg.pixels[i + 1] = static_cast<uint8_t>(qrImg.pixels[i + 1] * a / 255);
                    qrImg.pixels[i + 2] = static_cast<uint8_t>(qrImg.pixels[i + 2] * a / 255);
                }
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(qrImg.width), static_cast<UINT32>(qrImg.height)),
                                 qrImg.pixels.data(), static_cast<UINT32>(qrImg.width * 4), bp,
                                 st->qqBmp.ReleaseAndGetAddressOf());
            }
        }
        if (st->qqBmp) {
            rt->DrawBitmap(st->qqBmp.Get(), qrRect, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, nullptr);
        } else {
            rt->DrawRoundedRectangle(D2D1::RoundedRect(qrRect, 6.0f * d, 6.0f * d), setBrush(st, kColBorder), 1.0f * d);
        }
        drawTextFast(st, st->fmtSmall.Get(), L"扫码加入 QQ 交流群",
                     D2D1::RectF(qrLeft - 24.0f * d, qrRect.bottom + 4.0f * d, qrRight + 24.0f * d, qrRect.bottom + 20.0f * d),
                     kColTextSecond, DWRITE_TEXT_ALIGNMENT_CENTER);

        // 中间产品信息与标语
        float tx = ix + isz + 22.0f * d;
        float trR = qrLeft - 22.0f * d;
        drawTextFast(st, st->fmtTitle.Get(), L"YGShot 1.5",
                     D2D1::RectF(tx, iy + 2.0f * d, std::max(tx + 40.0f * d, trR), iy + 28.0f * d), kColTextPrimary);
        drawTextFast(st, st->fmtHead.Get(), L"最牛逼的截图录屏画布工具",
                     D2D1::RectF(tx, iy + 34.0f * d, std::max(tx + 40.0f * d, trR), iy + 58.0f * d), kColAccent);
        drawTextFast(st, st->fmtSmall.Get(), L"免费、简洁、高效、极速",
                     D2D1::RectF(tx, iy + 62.0f * d, std::max(tx + 40.0f * d, trR), iy + 82.0f * d), kColTextSecond);

        // 开源许可标注（卡片底部一行，11dp 单行，宽度已按 innerR 收敛，不换行不溢出）
        drawTextFast(st, st->fmtSmall.Get(), L"开源许可：GNU AGPL-3.0 · 第三方声明见 THIRD_PARTY_NOTICES.md",
                     D2D1::RectF(ix, cardTop + 168.0f * d, innerR - 24.0f * d, cardTop + 186.0f * d),
                     kColTextSecond);

        // 底部 GitHub 仓库按钮（点击默认浏览器打开）
        bool hovGh = st->hoverAboutGithub;
        rt->FillRoundedRectangle(D2D1::RoundedRect(st->rcAboutGithub, 9.0f * d, 9.0f * d),
                                 setBrush(st, hovGh ? 0xEFF6FF : 0xF8FAFC));
        rt->DrawRoundedRectangle(D2D1::RoundedRect(st->rcAboutGithub, 9.0f * d, 9.0f * d),
                                 setBrush(st, hovGh ? kColAccent : kColBorder), hovGh ? 1.2f * d : 1.0f * d);
        drawTextFast(st, st->fmtBodyBold.Get(), L"GitHub：https://github.com/lxiaoyang801-svg/YGShot",
                     st->rcAboutGithub, hovGh ? kColAccent : kColTextPrimary, DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    if (rt->EndDraw() == D2DERR_RECREATE_TARGET) {
        st->thumbCache.clear();
        st->qqBmp.Reset();
        st->qqLoadTried = false;
        st->dynBrush.Reset();
        st->rt.Reset();
    }
}

void repaintNow(SettingsWinState* st) {
    if (!st || !st->hwnd) return;
    InvalidateRect(st->hwnd, nullptr, FALSE);
    UpdateWindow(st->hwnd);
}

bool addCustomGroupIfNew(SettingsWinState* st, const std::wstring& name) {
    if (!st || name.empty() || st->settings.customGroups.size() >= kMaxCustomGroups) return false;
    std::wstring clean = name;
    if (clean.size() > kMaxGroupNameLen) clean.resize(kMaxGroupNameLen);
    for (const auto& ex : st->settings.customGroups) {
        if (_wcsicmp(ex.c_str(), clean.c_str()) == 0) return false;
    }
    st->settings.customGroups.push_back(std::move(clean));
    applyAndSaveSettings(st);
    return true;
}

void triggerCopyCard(SettingsWinState* st, int idx) {
    if (!st || idx < 0 || idx >= static_cast<int>(st->entries.size())) return;
    const auto& e = st->entries[idx];
    ImageBuffer img;
    if (!loadImageFromFile(HistoryStore::instance().imagePathOf(e.id), img) || img.empty()) return;
    if (!copyImageToClipboard(st->hwnd, img)) return;
    st->copyToastId = e.id;
    SetTimer(st->hwnd, kTimerCopyToast, 900, nullptr);
    repaintNow(st);
}

void triggerPinCard(SettingsWinState* st, int idx) {
    if (!st || idx < 0 || idx >= static_cast<int>(st->entries.size())) return;
    const auto& e = st->entries[idx];
    ImageBuffer img;
    if (!loadImageFromFile(HistoryStore::instance().imagePathOf(e.id), img) || img.empty()) return;
    st->preview.hide();
    if (st->cb.onPin) {
        POINT cur{};
        GetCursorPos(&cur);
        st->cb.onPin(img, cur);
    }
}

void triggerDeleteCard(SettingsWinState* st, int idx) {
    if (!st || idx < 0 || idx >= static_cast<int>(st->entries.size())) return;
    uint64_t id = st->entries[idx].id;
    st->preview.hide();
    KillTimer(st->hwnd, kTimerPreview);
    HistoryStore::instance().remove(id);
    st->thumbCache.erase(id);
    st->hoverCardIdx = -1;
    st->hoverCardAct = -1;
    reloadCollectionEntries(st);
    computeLayout(st);
    repaintNow(st);
}

void addTagChipUnique(SettingsWinState* st, const std::wstring& raw) {
    if (!st || st->tagModalTags.size() >= kMaxTagsPerImage) return;
    std::wstring t = trimSpaceW(raw);
    t.erase(std::remove(t.begin(), t.end(), L'|'), t.end());
    if (t.size() > kMaxTagLen) t.resize(kMaxTagLen);
    if (t.empty()) return;
    for (const auto& ex : st->tagModalTags) {
        if (_wcsicmp(ex.c_str(), t.c_str()) == 0) return;
    }
    st->tagModalTags.push_back(std::move(t));
}

void flushTagInputText(SettingsWinState* st, bool commitAll) {
    if (!st || !st->edtTagInput) return;
    int len = GetWindowTextLengthW(st->edtTagInput);
    if (len <= 0) return;
    std::wstring s(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(st->edtTagInput, s.data(), len + 1);
    s.resize(static_cast<size_t>(len));

    if (commitAll) {
        size_t pos = 0;
        while (pos < s.size()) {
            while (pos < s.size() && (std::iswspace(s[pos]) || s[pos] == L'\u3000')) ++pos;
            size_t end = pos;
            while (end < s.size() && !std::iswspace(s[end]) && s[end] != L'\u3000') ++end;
            if (end > pos) addTagChipUnique(st, s.substr(pos, end - pos));
            pos = end;
        }
        st->tagInputUpdating = true;
        SetWindowTextW(st->edtTagInput, L"");
        st->tagInputUpdating = false;
        return;
    }

    // 检查是否包含空格/全角空格：把空格前的词切出来变胶囊，保留末尾未输入完的部分
    bool hasSpace = false;
    for (wchar_t ch : s) {
        if (std::iswspace(ch) || ch == L'\u3000') { hasSpace = true; break; }
    }
    if (!hasSpace) return;

    std::wstring remainder;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t sp = pos;
        while (sp < s.size() && !std::iswspace(s[sp]) && s[sp] != L'\u3000') ++sp;
        if (sp < s.size()) {
            if (sp > pos) addTagChipUnique(st, s.substr(pos, sp - pos));
            pos = sp + 1;
            while (pos < s.size() && (std::iswspace(s[pos]) || s[pos] == L'\u3000')) ++pos;
        } else {
            remainder = s.substr(pos);
            break;
        }
    }
    st->tagInputUpdating = true;
    SetWindowTextW(st->edtTagInput, remainder.c_str());
    SendMessageW(st->edtTagInput, EM_SETSEL,
                 static_cast<WPARAM>(remainder.size()), static_cast<LPARAM>(remainder.size()));
    st->tagInputUpdating = false;
    computeTagModalLayout(st);
    computeTagPopoverLayout(st);
    updateSearchControlPlacement(st);
    repaintNow(st);
}

void closeTagModal(SettingsWinState* st, bool save) {
    if (!st || !st->tagModalOpen) return;
    if (save) {
        flushTagInputText(st, true);
        HistoryStore::instance().setTags(st->tagModalEntryId, st->tagModalTags);
    }
    st->tagModalOpen = false;
    st->tagModalEntryId = 0;
    st->tagModalTags.clear();
    st->tagModalChips.clear();
    st->hoverTagModalBtn = -1;
    st->hoverTagModalChip = -1;
    if (st->edtTagInput) {
        st->tagInputUpdating = true;
        SetWindowTextW(st->edtTagInput, L"");
        st->tagInputUpdating = false;
    }
    if (save) reloadCollectionEntries(st);
    computeLayout(st);
    repaintNow(st);
}

void openTagModal(SettingsWinState* st, int idx) {
    if (!st || idx < 0 || idx >= static_cast<int>(st->entries.size())) return;
    st->tagPopoverEntryId = 0;
    st->hoverTagPopoverIdx = -1;
    st->menuKind = InlineMenuKind::None;
    st->menuItems.clear();
    st->hoverMenuIdx = -1;
    st->preview.hide();
    KillTimer(st->hwnd, kTimerPreview);

    const auto& entry = st->entries[idx];
    st->tagModalOpen = true;
    st->tagModalEntryId = entry.id;
    st->tagModalTags = entry.tags;
    st->hoverTagModalBtn = -1;
    st->hoverTagModalChip = -1;
    if (st->edtTagInput) {
        st->tagInputUpdating = true;
        SetWindowTextW(st->edtTagInput, L"");
        st->tagInputUpdating = false;
    }
    computeTagModalLayout(st);
    computeTagPopoverLayout(st);
    updateSearchControlPlacement(st);
    repaintNow(st);
    if (st->edtTagInput) SetFocus(st->edtTagInput);
}

LRESULT CALLBACK tagEditSubProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = gSettingsWin;
    if (st && st->tagModalOpen) {
        if (msg == WM_KEYDOWN) {
            if (wp == VK_ESCAPE) {
                closeTagModal(st, false);
                return 0;
            }
            if (wp == VK_RETURN) {
                closeTagModal(st, true);
                return 0;
            }
            if (wp == VK_BACK && GetWindowTextLengthW(hwnd) == 0 && !st->tagModalTags.empty()) {
                st->tagModalTags.pop_back();
                computeTagModalLayout(st);
                updateSearchControlPlacement(st);
                repaintNow(st);
                return 0;
            }
        } else if (msg == WM_CHAR) {
            if (wp == VK_RETURN || wp == VK_ESCAPE) return 0;
            if (wp == L' ' || wp == L'\u3000') {
                flushTagInputText(st, true);
                computeTagModalLayout(st);
                updateSearchControlPlacement(st);
                repaintNow(st);
                return 0;
            }
        }
    }
    WNDPROC orig = st ? st->origTagEditProc : nullptr;
    return orig ? CallWindowProcW(orig, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
}

void closeInlineMenu(SettingsWinState* st) {
    if (!st) return;
    st->menuKind = InlineMenuKind::None;
    st->menuTargetEntryId = 0;
    st->menuTargetGroupIdx = -1;
    st->rcMenuBox = {};
    st->menuItems.clear();
    st->hoverMenuIdx = -1;
}

void openInlineMenu(SettingsWinState* st, InlineMenuKind kind, const D2D1_RECT_F& anchorRc,
                    std::vector<InlineMenuItem> items, float minW = 128.0f, float maxW = 210.0f) {
    if (!st || items.empty()) return;
    ensureCachedFormats(st);
    const float d = st->dpi;
    st->preview.hide();
    KillTimer(st->hwnd, kTimerPreview);
    st->tagPopoverEntryId = 0;
    st->hoverTagPopoverIdx = -1;
    computeTagPopoverLayout(st);

    float contentW = minW * d;
    for (const auto& it : items) {
        float w = measureSingleLineW(st->fmtBodyBold.Get(), it.label) + (it.checked ? 38.0f : 26.0f) * d;
        contentW = std::max(contentW, w);
    }
    const float menuW = std::min(contentW, std::min(maxW * d, (st->cardBox.right - st->cardBox.left) - 20.0f * d));
    const float padY = 4.0f * d;
    const float itemH = 25.0f * d;
    const float sepH = 6.0f * d;
    float menuH = padY * 2.0f;
    for (const auto& it : items) {
        menuH += itemH + (it.separatorAfter ? sepH : 0.0f);
    }

    float mx = std::clamp(anchorRc.left, st->cardBox.left + 8.0f * d, st->cardBox.right - 8.0f * d - menuW);
    float my = anchorRc.bottom + 4.0f * d;
    if (my + menuH > st->cardBox.bottom - 8.0f * d) {
        my = anchorRc.top - 4.0f * d - menuH;
    }
    my = std::clamp(my, st->cardBox.top + 8.0f * d, std::max(st->cardBox.top + 8.0f * d, st->cardBox.bottom - 8.0f * d - menuH));

    st->menuKind = kind;
    st->hoverMenuIdx = -1;
    st->rcMenuBox = D2D1::RectF(mx, my, mx + menuW, my + menuH);
    float iy = my + padY;
    for (auto& it : items) {
        it.rc = D2D1::RectF(mx + 4.0f * d, iy, mx + menuW - 4.0f * d, iy + itemH);
        iy += itemH + (it.separatorAfter ? sepH : 0.0f);
    }
    st->menuItems = std::move(items);
    repaintNow(st);
}

void showCardGroupDropdown(SettingsWinState* st, int idx, const D2D1_RECT_F& anchorRc) {
    if (!st || idx < 0 || idx >= static_cast<int>(st->entries.size())) return;
    const HistoryEntry entry = st->entries[idx];

    std::vector<InlineMenuItem> items;
    for (size_t i = 0; i < st->settings.customGroups.size(); ++i) {
        const auto& g = st->settings.customGroups[i];
        InlineMenuItem it;
        it.label = g;
        it.cmd = 300 + static_cast<int>(i);
        it.checked = (_wcsicmp(entry.group.c_str(), g.c_str()) == 0);
        items.push_back(std::move(it));
    }
    if (!entry.group.empty()) {
        if (!items.empty()) items.back().separatorAfter = true;
        InlineMenuItem it;
        it.label = tr(StrId::GroupNone);
        it.cmd = 500;
        items.push_back(std::move(it));
    }
    if (items.empty()) {
        InlineMenuItem it;
        it.label = tr(StrId::GroupEmptyHint);
        it.cmd = 0;
        it.disabled = true;
        items.push_back(std::move(it));
    }

    st->menuTargetEntryId = entry.id;
    st->menuTargetGroupIdx = -1;
    openInlineMenu(st, InlineMenuKind::CardGroup, anchorRc, std::move(items), 144.0f, 204.0f);
}

void showOverflowGroupsMenu(SettingsWinState* st, const D2D1_RECT_F& anchorRc) {
    if (!st || st->overflowGroupIdxs.empty()) return;
    std::vector<InlineMenuItem> items;
    for (int gIdx : st->overflowGroupIdxs) {
        if (gIdx < 0 || gIdx >= static_cast<int>(st->settings.customGroups.size())) continue;
        const auto& name = st->settings.customGroups[gIdx];
        InlineMenuItem it;
        it.label = name;
        it.cmd = 600 + gIdx;
        it.checked = (st->activeGroupKind == 3 && _wcsicmp(st->activeCustomGroup.c_str(), name.c_str()) == 0);
        items.push_back(std::move(it));
    }
    st->menuTargetEntryId = 0;
    st->menuTargetGroupIdx = -1;
    openInlineMenu(st, InlineMenuKind::OverflowGroups, anchorRc, std::move(items), 132.0f, 200.0f);
}

void showCustomGroupContextMenu(SettingsWinState* st, int customIdx, POINT clientPt) {
    if (!st || customIdx < 0 || customIdx >= static_cast<int>(st->settings.customGroups.size())) return;
    std::vector<InlineMenuItem> items;
    InlineMenuItem r; r.label = tr(StrId::GroupRename); r.cmd = 1; items.push_back(std::move(r));
    InlineMenuItem del; del.label = tr(StrId::GroupDelete); del.cmd = 2; del.danger = true; items.push_back(std::move(del));

    st->menuTargetEntryId = 0;
    st->menuTargetGroupIdx = customIdx;
    D2D1_RECT_F anchor = D2D1::RectF(static_cast<float>(clientPt.x), static_cast<float>(clientPt.y),
                                     static_cast<float>(clientPt.x), static_cast<float>(clientPt.y));
    openInlineMenu(st, InlineMenuKind::GroupContext, anchor, std::move(items), 120.0f, 168.0f);
}

void executeInlineMenuCommand(SettingsWinState* st, InlineMenuKind kind, int cmd, uint64_t entryId, int groupIdx) {
    if (!st || cmd <= 0) return;
    if (kind == InlineMenuKind::OverflowGroups) {
        int gIdx = cmd - 600;
        if (gIdx < 0 || gIdx >= static_cast<int>(st->settings.customGroups.size())) return;
        st->activeGroupKind = 3;
        st->activeCustomGroup = st->settings.customGroups[gIdx];
        st->scrollY = 0.0f;
    } else if (kind == InlineMenuKind::CardGroup) {
        if (cmd >= 300 && cmd < 300 + static_cast<int>(st->settings.customGroups.size())) {
            HistoryStore::instance().setGroup(entryId, st->settings.customGroups[cmd - 300]);
        } else if (cmd == 500) {
            HistoryStore::instance().setGroup(entryId, L"");
        }
    } else if (kind == InlineMenuKind::GroupContext) {
        if (groupIdx < 0 || groupIdx >= static_cast<int>(st->settings.customGroups.size())) return;
        std::wstring oldName = st->settings.customGroups[groupIdx];
        if (cmd == 1) {
            std::wstring newName;
            if (promptGroupName(st->hInst, st->hwnd, st->dpi, tr(StrId::GroupPromptRename), oldName, newName) &&
                _wcsicmp(newName.c_str(), oldName.c_str()) != 0) {
                bool dup = false;
                for (const auto& ex : st->settings.customGroups) {
                    if (_wcsicmp(ex.c_str(), newName.c_str()) == 0) { dup = true; break; }
                }
                if (!dup) {
                    st->settings.customGroups[groupIdx] = newName;
                    HistoryStore::instance().renameOrClearGroup(oldName, newName);
                    if (st->activeGroupKind == 3 && _wcsicmp(st->activeCustomGroup.c_str(), oldName.c_str()) == 0) {
                        st->activeCustomGroup = newName;
                    }
                    applyAndSaveSettings(st);
                }
            }
        } else if (cmd == 2) {
            st->settings.customGroups.erase(st->settings.customGroups.begin() + groupIdx);
            HistoryStore::instance().renameOrClearGroup(oldName, L"");
            if (st->activeGroupKind == 3 && _wcsicmp(st->activeCustomGroup.c_str(), oldName.c_str()) == 0) {
                st->activeGroupKind = 0;
                st->activeCustomGroup.clear();
            }
            applyAndSaveSettings(st);
        }
    }
    reloadCollectionEntries(st);
    computeLayout(st);
    repaintNow(st);
}

void applyChosenLanguage(SettingsWinState* st, int chosen) {
    if (!st || !st->hwnd) return;
    st->langDropdownOpen = false;
    st->hoverLangItem = -1;
    langChoose(chosen);
    st->settings.langCode = langCode(chosen);
    applyAndSaveSettings(st);

    SetWindowTextW(st->hwnd, tr(StrId::SettingsTitle));
    if (st->edtSearch) {
        SendMessageW(st->edtSearch, 0x1501 /*EM_SETCUEBANNER*/, TRUE,
                     reinterpret_cast<LPARAM>(tr(StrId::SearchPlaceholder)));
    }
    if (st->edtTagInput) {
        SendMessageW(st->edtTagInput, 0x1501 /*EM_SETCUEBANNER*/, TRUE,
                     reinterpret_cast<LPARAM>(tr(StrId::TagInputHint)));
    }
    computeLayout(st);
    repaintNow(st);
}

void switchPage(SettingsWinState* st, SettingsPage p) {
    if (!st) return;
    cancelRecording(st);
    if (st->tagModalOpen) closeTagModal(st, false);
    st->langDropdownOpen = false;
    st->hoverLangItem = -1;
    closeInlineMenu(st);
    st->tagPopoverEntryId = 0;
    st->hoverTagPopoverIdx = -1;
    st->preview.hide();
    KillTimer(st->hwnd, kTimerPreview);
    st->page = p;
    st->hoverCardIdx = -1;
    st->hoverCardAct = -1;
    if (p == SettingsPage::General) {
        st->autoStart = isAutoStartEnabled();
    } else if (p == SettingsPage::Translate) {
        syncTranslateEditTexts(st);
    } else if (p == SettingsPage::Collection) {
        reloadCollectionEntries(st);
    }
    computeLayout(st);
    repaintNow(st);
}

LRESULT CALLBACK settingsWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = gSettingsWin;
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        float d = st ? st->dpi : 1.0f;
        mmi->ptMinTrackSize.x = static_cast<LONG>(std::lround(680.0f * d));
        mmi->ptMinTrackSize.y = static_cast<LONG>(std::lround(440.0f * d));
        return 0;
    }

    case WM_DPICHANGED:
        if (st) {
            const UINT newDpi = HIWORD(wp);
            if (newDpi > 0) {
                st->dpi = std::clamp(static_cast<float>(newDpi) / 96.0f, 1.0f, 4.0f);
                ensureCachedFormats(st, true);
                HFONT newFont = CreateFontW(-static_cast<int>(std::lround(12.5f * st->dpi)), 0, 0, 0, FW_NORMAL,
                                            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
                if (newFont) {
                    if (st->edtSearch) SendMessageW(st->edtSearch, WM_SETFONT, reinterpret_cast<WPARAM>(newFont), FALSE);
                    if (st->edtTagInput) SendMessageW(st->edtTagInput, WM_SETFONT, reinterpret_cast<WPARAM>(newFont), FALSE);
                    if (st->searchFont) DeleteObject(st->searchFont);
                    st->searchFont = newFont;
                }
            }
            if (const auto* prc = reinterpret_cast<const RECT*>(lp)) {
                SetWindowPos(hwnd, nullptr, prc->left, prc->top,
                             prc->right - prc->left, prc->bottom - prc->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            computeLayout(st);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_SIZE:
        if (st) {
            st->winW = LOWORD(lp);
            st->winH = HIWORD(lp);
            if (st->rt) {
                st->rt->Resize(D2D1::SizeU(static_cast<UINT32>(std::max(1, st->winW)),
                                           static_cast<UINT32>(std::max(1, st->winH))));
            }
            st->preview.hide();
            closeInlineMenu(st);
            computeLayout(st);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(hwnd, &ps);
        if (st) renderSettingsWindow(st);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLOREDIT:
        if (st && (reinterpret_cast<HWND>(lp) == st->edtSearch ||
                   reinterpret_cast<HWND>(lp) == st->edtTagInput ||
                   reinterpret_cast<HWND>(lp) == st->edtTransUrl ||
                   reinterpret_cast<HWND>(lp) == st->edtTransModel ||
                   reinterpret_cast<HWND>(lp) == st->edtTransKey ||
                   reinterpret_cast<HWND>(lp) == st->edtTransPrompt)) {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, RGB(23, 23, 23));
            SetBkColor(dc, RGB(255, 255, 255));
            return reinterpret_cast<LRESULT>(st->searchBgBrush);
        }
        break;

    case WM_COMMAND:
        if (st && LOWORD(wp) == IDC_SEARCH_EDIT && HIWORD(wp) == EN_CHANGE) {
            int len = GetWindowTextLengthW(st->edtSearch);
            st->searchQuery.assign(static_cast<size_t>(std::max(0, len)) + 1, L'\0');
            if (len > 0) GetWindowTextW(st->edtSearch, st->searchQuery.data(), len + 1);
            st->searchQuery.resize(static_cast<size_t>(std::max(0, len)));
            st->scrollY = 0.0f;
            st->preview.hide();
            reloadCollectionEntries(st);
            computeLayout(st);
            repaintNow(st);
            return 0;
        }
        if (st && LOWORD(wp) == IDC_TAG_MODAL_EDIT && HIWORD(wp) == EN_CHANGE &&
            st->tagModalOpen && !st->tagInputUpdating) {
            flushTagInputText(st, false);
            return 0;
        }
        if (st && !st->transEditUpdating && HIWORD(wp) == EN_CHANGE &&
            (LOWORD(wp) == IDC_TRANS_URL_EDIT || LOWORD(wp) == IDC_TRANS_MODEL_EDIT ||
             LOWORD(wp) == IDC_TRANS_KEY_EDIT || LOWORD(wp) == IDC_TRANS_PROMPT_EDIT)) {
            auto readEdit = [](HWND h) -> std::wstring {
                if (!h) return {};
                int len = GetWindowTextLengthW(h);
                std::wstring s(static_cast<size_t>(std::max(0, len)) + 1, L'\0');
                if (len > 0) GetWindowTextW(h, s.data(), len + 1);
                s.resize(static_cast<size_t>(std::max(0, len)));
                return s;
            };
            if (LOWORD(wp) == IDC_TRANS_URL_EDIT) st->settings.translateBaseUrl = readEdit(st->edtTransUrl);
            else if (LOWORD(wp) == IDC_TRANS_MODEL_EDIT) st->settings.translateModel = readEdit(st->edtTransModel);
            else if (LOWORD(wp) == IDC_TRANS_KEY_EDIT) st->settings.translateApiKey = readEdit(st->edtTransKey);
            else if (LOWORD(wp) == IDC_TRANS_PROMPT_EDIT) {
                std::wstring txt = crLfToLf(readEdit(st->edtTransPrompt));
                st->settings.translatePrompt = (txt == defaultTranslatePrompt()) ? std::wstring() : txt;
            }
            applyAndSaveSettings(st);
            return 0;
        }
        break;

    case WM_TIMER:
        if (st && wp == kTimerPreview) {
            KillTimer(hwnd, kTimerPreview);
            if (st->page == SettingsPage::Collection && st->hoverCardIdx >= 0 &&
                st->hoverCardIdx < static_cast<int>(st->entries.size()) &&
                st->hoverCardAct < 0 && st->pendingPreviewId == st->entries[st->hoverCardIdx].id) {
                uint64_t id = st->entries[st->hoverCardIdx].id;
                st->preview.show(st->hInst, hwnd, id, HistoryStore::instance().imagePathOf(id));
            }
            return 0;
        }
        if (st && wp == kTimerCopyToast) {
            KillTimer(hwnd, kTimerCopyToast);
            st->copyToastId = 0;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        break;

    case WM_ACTIVATE:
        if (st && LOWORD(wp) == WA_INACTIVE) {
            st->preview.hide();
            KillTimer(hwnd, kTimerPreview);
            if (st->recordingSlot >= 0) {
                cancelRecording(st);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (st->langDropdownOpen) {
                st->langDropdownOpen = false;
                st->hoverLangItem = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (st->menuKind != InlineMenuKind::None) {
                closeInlineMenu(st);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        return 0;

    case WM_MOUSEWHEEL:
        if (st && st->tagModalOpen) return 0;
        if (st && (st->page == SettingsPage::Collection || st->page == SettingsPage::Hotkeys) && st->maxScrollY > 0.0f) {
            int delta = GET_WHEEL_DELTA_WPARAM(wp);
            st->scrollY = std::clamp(st->scrollY - static_cast<float>(delta) * 0.65f * st->dpi, 0.0f, st->maxScrollY);
            st->hoverHotkey = -1;
            st->hoverCardIdx = -1;
            st->hoverCardAct = -1;
            st->hoverCardTagIdx = -1;
            st->tagPopoverEntryId = 0;
            st->hoverTagPopoverIdx = -1;
            closeInlineMenu(st);
            st->preview.hide();
            KillTimer(hwnd, kTimerPreview);
            computeLayout(st);
            repaintNow(st);
            return 0;
        }
        break;

    case WM_MOUSEMOVE:
        if (st) {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (st->tagModalOpen) {
                int oldB = st->hoverTagModalBtn, oldC = st->hoverTagModalChip;
                st->hoverTagModalBtn = -1;
                st->hoverTagModalChip = -1;
                if (ptInF(pt, st->rcTagModalCancel)) st->hoverTagModalBtn = 0;
                else if (ptInF(pt, st->rcTagModalOk)) st->hoverTagModalBtn = 1;
                else {
                    for (int ti = 0; ti < static_cast<int>(st->tagModalChips.size()); ++ti) {
                        if (ptInF(pt, st->tagModalChips[ti].rc)) { st->hoverTagModalChip = ti; break; }
                    }
                }
                SetCursor(LoadCursorW(nullptr, (st->hoverTagModalBtn >= 0 || st->hoverTagModalChip >= 0) ? IDC_HAND : IDC_ARROW));
                if (oldB != st->hoverTagModalBtn || oldC != st->hoverTagModalChip) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (st->menuKind != InlineMenuKind::None && ptInF(pt, st->rcMenuBox)) {
                int oldM = st->hoverMenuIdx;
                st->hoverMenuIdx = -1;
                for (int mi = 0; mi < static_cast<int>(st->menuItems.size()); ++mi) {
                    if (!st->menuItems[mi].disabled && ptInF(pt, st->menuItems[mi].rc)) {
                        st->hoverMenuIdx = mi;
                        break;
                    }
                }
                st->pendingPreviewId = 0;
                KillTimer(hwnd, kTimerPreview);
                st->preview.hide();
                SetCursor(LoadCursorW(nullptr, st->hoverMenuIdx >= 0 ? IDC_HAND : IDC_ARROW));
                if (oldM != st->hoverMenuIdx) InvalidateRect(hwnd, nullptr, FALSE);
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                return 0;
            }
            if (st->hoverMenuIdx != -1) {
                st->hoverMenuIdx = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (st->page == SettingsPage::General && st->langDropdownOpen && ptInF(pt, st->rcLangDropBox)) {
                int oldL = st->hoverLangItem;
                st->hoverLangItem = -1;
                for (int i = 0; i < LG_COUNT + 1; ++i) {
                    if (ptInF(pt, st->rcLangItems[i])) { st->hoverLangItem = i; break; }
                }
                SetCursor(LoadCursorW(nullptr, st->hoverLangItem >= 0 ? IDC_HAND : IDC_ARROW));
                if (oldL != st->hoverLangItem) InvalidateRect(hwnd, nullptr, FALSE);
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                return 0;
            }
            if (st->hoverLangItem != -1) {
                st->hoverLangItem = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (st->tagPopoverEntryId != 0 && ptInF(pt, st->rcTagPopover)) {
                int oldP = st->hoverTagPopoverIdx;
                st->hoverTagPopoverIdx = -1;
                if (st->rcTagPopoverAdd.right > st->rcTagPopoverAdd.left && ptInF(pt, st->rcTagPopoverAdd)) st->hoverTagPopoverIdx = -2;
                else {
                    for (int ti = 0; ti < static_cast<int>(st->tagPopoverChips.size()); ++ti) {
                        if (ptInF(pt, st->tagPopoverChips[ti].rc)) { st->hoverTagPopoverIdx = ti; break; }
                    }
                }
                st->pendingPreviewId = 0;
                KillTimer(hwnd, kTimerPreview);
                st->preview.hide();
                SetCursor(LoadCursorW(nullptr, st->hoverTagPopoverIdx != -1 ? IDC_HAND : IDC_ARROW));
                if (oldP != st->hoverTagPopoverIdx) InvalidateRect(hwnd, nullptr, FALSE);
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                return 0;
            }
            if (st->hoverTagPopoverIdx != -1) {
                st->hoverTagPopoverIdx = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (st->draggingScroll && st->maxScrollY > 0.0f) {
                float trackSpan = (st->rcScrollTrack.bottom - st->rcScrollTrack.top) -
                                  (st->rcScrollThumb.bottom - st->rcScrollThumb.top);
                if (trackSpan > 1.0f) {
                    float dy = static_cast<float>(pt.y) - st->scrollDragStartY;
                    st->scrollY = std::clamp(st->scrollDragStartVal + dy / trackSpan * st->maxScrollY,
                                             0.0f, st->maxScrollY);
                    computeLayout(st);
                    repaintNow(st);
                }
                return 0;
            }

            int oldNav = st->hoverNav, oldGen = st->hoverGeneral, oldHk = st->hoverHotkey;
            int oldTp = st->hoverTransProv;
            bool oldTt = st->hoverTransTest, oldTr = st->hoverTransResetPrompt;
            int oldGp = st->hoverGroupPill, oldPill = st->hoverTimePill, oldFoot = st->hoverFooterBtn;
            int oldCard = st->hoverCardIdx, oldAct = st->hoverCardAct, oldTagIdx = st->hoverCardTagIdx;
            bool oldFlt = st->hoverFilterBtn, oldClr = st->hoverSearchClear, oldGh = st->hoverAboutGithub;

            st->hoverNav = -1;
            for (int i = 0; i < 5; ++i) {
                if (ptInF(pt, st->navRects[i])) { st->hoverNav = i; break; }
            }

            st->hoverGeneral = -1;
            st->hoverHotkey = -1;
            st->hoverTransProv = -1;
            st->hoverTransTest = false;
            st->hoverTransResetPrompt = false;
            st->hoverGroupPill = -1;
            st->hoverFilterBtn = false;
            st->hoverTimePill = -1;
            st->hoverFooterBtn = -1;
            st->hoverCardIdx = -1;
            st->hoverCardAct = -1;
            st->hoverCardTagIdx = -1;
            st->hoverSearchClear = false;
            st->hoverAboutGithub = false;

            if (st->page == SettingsPage::General) {
                if (ptInF(pt, st->rcAutoSwitch)) st->hoverGeneral = 0;
                else if (ptInF(pt, st->rcLangCombo)) st->hoverGeneral = 1;
                else if (ptInF(pt, st->rcAutoSaveSwitch)) st->hoverGeneral = 2;
                else if (ptInF(pt, st->rcOcrModePanel)) st->hoverGeneral = 3;
                else if (ptInF(pt, st->rcOcrModeOverlay)) st->hoverGeneral = 4;
                else if (ptInF(pt, st->rcSmartSelSwitch)) st->hoverGeneral = 5;
            } else if (st->page == SettingsPage::Hotkeys) {
                if (ptInF(pt, st->rcHkViewport)) {
                    if (ptInF(pt, st->rcHkCapBox)) st->hoverHotkey = 0;
                    else if (ptInF(pt, st->rcHkCapReset)) st->hoverHotkey = 1;
                    else if (ptInF(pt, st->rcHkCanBox)) st->hoverHotkey = 2;
                    else if (ptInF(pt, st->rcHkCanReset)) st->hoverHotkey = 3;
                    else if (ptInF(pt, st->rcHkPassBox)) st->hoverHotkey = 4;
                    else if (ptInF(pt, st->rcHkPassReset)) st->hoverHotkey = 5;
                    else if (ptInF(pt, st->rcHkRecBox)) st->hoverHotkey = 6;
                    else if (ptInF(pt, st->rcHkRecReset)) st->hoverHotkey = 7;
                    else if (ptInF(pt, st->rcHkPinClipBox)) st->hoverHotkey = 8;
                    else if (ptInF(pt, st->rcHkPinClipReset)) st->hoverHotkey = 9;
                    else if (ptInF(pt, st->rcHkColBox)) st->hoverHotkey = 10;
                    else if (ptInF(pt, st->rcHkColReset)) st->hoverHotkey = 11;
                    else if (ptInF(pt, st->rcHkResetAll)) st->hoverHotkey = 12;
                }
            } else if (st->page == SettingsPage::Translate) {
                for (int i = 0; i < 4; ++i) {
                    if (ptInF(pt, st->rcTransProvBtns[i])) { st->hoverTransProv = i; break; }
                }
                if (st->settings.translateProvider != TranslateOffline) {
                    if (ptInF(pt, st->rcTransTestBtn)) st->hoverTransTest = true;
                    else if (ptInF(pt, st->rcTransResetPrompt)) st->hoverTransResetPrompt = true;
                }
            } else if (st->page == SettingsPage::Collection) {
                for (int i = 0; i < static_cast<int>(st->groupPills.size()); ++i) {
                    if (ptInF(pt, st->groupPills[i].rc)) { st->hoverGroupPill = i; break; }
                }
                st->hoverFilterBtn = ptInF(pt, st->rcFilterBtn);
                if (st->filterBarOpen) {
                    for (int i = 0; i < 4; ++i) {
                        if (ptInF(pt, st->rcTimePills[i])) { st->hoverTimePill = i; break; }
                    }
                    if (!st->searchQuery.empty() && ptInF(pt, st->rcSearchClear)) {
                        st->hoverSearchClear = true;
                    }
                }
                if (ptInF(pt, st->rcOpenDir)) st->hoverFooterBtn = 0;
                else if (ptInF(pt, st->rcClearAll)) st->hoverFooterBtn = 1;

                if (ptInF(pt, st->rcGridViewport)) {
                    for (const auto& cl : st->cardLayouts) {
                        if (ptInF(pt, cl.card)) {
                            st->hoverCardIdx = cl.entryIdx;
                            if (ptInF(pt, cl.btnCopy)) st->hoverCardAct = 0;
                            else if (ptInF(pt, cl.btnPin)) st->hoverCardAct = 1;
                            else if (ptInF(pt, cl.btnGroup)) st->hoverCardAct = 2;
                            else if (ptInF(pt, cl.btnDel)) st->hoverCardAct = 3;
                            else if (cl.rcMoreTag.right > cl.rcMoreTag.left && ptInF(pt, cl.rcMoreTag)) {
                                st->hoverCardAct = 4; st->hoverCardTagIdx = -4;
                            } else if (cl.rcAddTag.right > cl.rcAddTag.left && ptInF(pt, cl.rcAddTag)) { st->hoverCardAct = 4; st->hoverCardTagIdx = -2; }
                            else if (cl.rcSourceTag.right > cl.rcSourceTag.left && ptInF(pt, cl.rcSourceTag)) {
                                st->hoverCardAct = 4; st->hoverCardTagIdx = -3;
                            } else {
                                for (int ti = 0; ti < static_cast<int>(cl.tagChips.size()); ++ti) {
                                    if (ptInF(pt, cl.tagChips[ti].rc)) {
                                        st->hoverCardAct = 4;
                                        st->hoverCardTagIdx = ti;
                                        break;
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
            } else if (st->page == SettingsPage::About) {
                st->hoverAboutGithub = ptInF(pt, st->rcAboutGithub);
            }

            if (st->page == SettingsPage::Collection && st->hoverCardIdx >= 0 && st->hoverCardAct < 0 &&
                ptInF(pt, st->cardLayouts[st->hoverCardIdx].thumb)) {
                uint64_t id = st->entries[st->hoverCardIdx].id;
                if (st->pendingPreviewId != id) {
                    st->pendingPreviewId = id;
                    st->preview.hide();
                    SetTimer(hwnd, kTimerPreview, 240, nullptr);
                }
            } else {
                st->pendingPreviewId = 0;
                KillTimer(hwnd, kTimerPreview);
                st->preview.hide();
            }

            bool hand = (st->hoverNav >= 0 || st->hoverGeneral >= 0 || st->hoverHotkey >= 0 ||
                         st->hoverTransProv >= 0 || st->hoverTransTest || st->hoverTransResetPrompt ||
                         st->hoverGroupPill >= 0 || st->hoverFilterBtn || st->hoverTimePill >= 0 ||
                         st->hoverFooterBtn >= 0 || st->hoverSearchClear || st->hoverCardIdx >= 0 ||
                         st->hoverAboutGithub);
            SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));

            if (oldNav != st->hoverNav || oldGen != st->hoverGeneral || oldHk != st->hoverHotkey ||
                oldTp != st->hoverTransProv || oldTt != st->hoverTransTest || oldTr != st->hoverTransResetPrompt ||
                oldGp != st->hoverGroupPill || oldFlt != st->hoverFilterBtn ||
                oldPill != st->hoverTimePill || oldFoot != st->hoverFooterBtn ||
                oldCard != st->hoverCardIdx || oldAct != st->hoverCardAct ||
                oldTagIdx != st->hoverCardTagIdx || oldClr != st->hoverSearchClear ||
                oldGh != st->hoverAboutGithub) {
                InvalidateRect(hwnd, nullptr, FALSE);
            }

            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            return 0;
        }
        break;

    case WM_MOUSELEAVE:
        if (st && !st->draggingScroll) {
            st->hoverNav = st->hoverGeneral = st->hoverHotkey = st->hoverGroupPill = -1;
            st->hoverTransProv = -1;
            st->hoverTransTest = false;
            st->hoverTransResetPrompt = false;
            st->hoverTimePill = st->hoverFooterBtn = st->hoverCardIdx = st->hoverCardAct = st->hoverCardTagIdx = -1;
            st->hoverTagPopoverIdx = -1;
            st->hoverLangItem = -1;
            st->hoverMenuIdx = -1;
            st->hoverFilterBtn = st->hoverSearchClear = st->hoverAboutGithub = false;
            st->pendingPreviewId = 0;
            KillTimer(hwnd, kTimerPreview);
            st->preview.hide();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_APP_REC_COMMIT:
        if (st && st->recordingSlot >= 0) {
            HotkeySpec picked = st->recPeak;
            commitRecording(st, picked);
            repaintNow(st);
        }
        return 0;

    case WM_APP_REC_CANCEL:
        if (st && st->recordingSlot >= 0) {
            cancelRecording(st);
            repaintNow(st);
        }
        return 0;

    case WM_APP_REC_CLEAR:
        if (st && st->recordingSlot >= 0) {
            st->rejectedSlot = -1;
            if (st->recordingSlot == 0) st->settings.hkCapture = {};
            else if (st->recordingSlot == 1) st->settings.hkCanvas = {};
            else if (st->recordingSlot == 2) st->settings.hkCanvasPass = {};
            else if (st->recordingSlot == 3) st->settings.hkRecord = {};
            else if (st->recordingSlot == 4) st->settings.hkPinClipboard = {};
            else if (st->recordingSlot == 5) st->settings.hkCollection = {};
            cancelRecording(st);
            applyAndSaveSettings(st);
            repaintNow(st);
        }
        return 0;

    case WM_APP_REC_REPAINT:
        if (st && st->recordingSlot >= 0) {
            repaintNow(st);
        }
        return 0;

    case WM_APP_TRANS_TEST_DONE: {
        auto* trRes = reinterpret_cast<TranslateBatchResult*>(lp);
        if (trRes) {
            if (st && static_cast<uint32_t>(wp) == st->transTestSeq) {
                st->transTesting = false;
                st->transTestOk = trRes->ok;
                if (trRes->ok && !trRes->lines.empty()) {
                    wchar_t buf[256]{};
                    swprintf_s(buf, tr(StrId::TransTestOkFmt), trRes->elapsedMs, trRes->lines[0].c_str());
                    st->transTestMsg = buf;
                } else {
                    st->transTestMsg = trRes->error.empty() ? L"测试失败" : trRes->error;
                }
                repaintNow(st);
            }
            delete trRes;
        }
        return 0;
    }

    case WM_RBUTTONDOWN:
        if (st && st->recordingSlot >= 0) {
            if (!st->recPeak.empty() && !st->recPeak.hasMouse() && st->recPeak.totalCount() < 3) {
                HotkeySpec picked = st->recPeak;
                if (appendKeyToHotkey(picked, VK_RBUTTON)) {
                    st->recSuppressNextRUp = true;
                    commitRecording(st, picked);
                    repaintNow(st);
                    return 0;
                }
            }
            st->recSuppressNextRUp = true;
            cancelRecording(st);
            repaintNow(st);
            return 0;
        }
        break;

    case WM_RBUTTONUP:
        if (st && st->recSuppressNextRUp) {
            st->recSuppressNextRUp = false;
            return 0;
        }
        if (st && st->tagModalOpen) return 0;
        if (st && st->page == SettingsPage::Collection) {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            for (const auto& gp : st->groupPills) {
                if (gp.kind == 3 && ptInF(pt, gp.rc)) {
                    showCustomGroupContextMenu(st, gp.customIdx, pt);
                    return 0;
                }
            }
        }
        break;

    case WM_LBUTTONDOWN:
        if (st) {
            // 正在录制且已按住至少 1 个键盘键时，点击鼠标左键直接录为“单键/组合键 + 左键”
            if (st->recordingSlot >= 0 && !st->recPeak.empty() && !st->recPeak.hasMouse() && st->recPeak.totalCount() < 3) {
                HotkeySpec picked = st->recPeak;
                if (appendKeyToHotkey(picked, VK_LBUTTON)) {
                    commitRecording(st, picked);
                    repaintNow(st);
                    return 0;
                }
            }
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (st->tagModalOpen) {
                if (ptInF(pt, st->rcTagModalCancel)) { closeTagModal(st, false); return 0; }
                if (ptInF(pt, st->rcTagModalOk))     { closeTagModal(st, true);  return 0; }
                for (int ti = 0; ti < static_cast<int>(st->tagModalChips.size()); ++ti) {
                    if (ptInF(pt, st->tagModalChips[ti].rc)) {
                        st->tagModalTags.erase(st->tagModalTags.begin() + ti);
                        st->hoverTagModalChip = -1;
                        computeTagModalLayout(st);
                        updateSearchControlPlacement(st);
                        repaintNow(st);
                        if (st->edtTagInput) SetFocus(st->edtTagInput);
                        return 0;
                    }
                }
                if (ptInF(pt, st->rcTagModalInputBox)) {
                    if (st->edtTagInput) SetFocus(st->edtTagInput);
                    return 0;
                }
                if (!ptInF(pt, st->rcTagModalBox)) {
                    closeTagModal(st, false);
                }
                return 0;
            }
            uint64_t closedPopoverId = 0;
            if (st->tagPopoverEntryId != 0) {
                if (ptInF(pt, st->rcTagPopover)) {
                    uint64_t targetId = st->tagPopoverEntryId;
                    bool hitAny = (st->rcTagPopoverAdd.right > st->rcTagPopoverAdd.left && ptInF(pt, st->rcTagPopoverAdd));
                    if (!hitAny) {
                        for (const auto& chip : st->tagPopoverChips) {
                            if (ptInF(pt, chip.rc)) { hitAny = true; break; }
                        }
                    }
                    if (hitAny) {
                        int eIdx = -1;
                        for (int i = 0; i < static_cast<int>(st->entries.size()); ++i) {
                            if (st->entries[i].id == targetId) { eIdx = i; break; }
                        }
                        if (eIdx >= 0) openTagModal(st, eIdx);
                    }
                    return 0;
                }
                closedPopoverId = st->tagPopoverEntryId;
                st->tagPopoverEntryId = 0;
                st->hoverTagPopoverIdx = -1;
                computeTagPopoverLayout(st);
                repaintNow(st);
            }
            InlineMenuKind closedMenuKind = InlineMenuKind::None;
            uint64_t closedMenuEntryId = 0;
            if (st->menuKind != InlineMenuKind::None) {
                if (ptInF(pt, st->rcMenuBox)) {
                    for (const auto& it : st->menuItems) {
                        if (!it.disabled && it.cmd > 0 && ptInF(pt, it.rc)) {
                            InlineMenuKind k = st->menuKind;
                            uint64_t eid = st->menuTargetEntryId;
                            int gidx = st->menuTargetGroupIdx;
                            int cmd = it.cmd;
                            closeInlineMenu(st);
                            repaintNow(st);
                            executeInlineMenuCommand(st, k, cmd, eid, gidx);
                            return 0;
                        }
                    }
                    return 0;
                }
                closedMenuKind = st->menuKind;
                closedMenuEntryId = st->menuTargetEntryId;
                closeInlineMenu(st);
                repaintNow(st);
            }
            bool closedLangDrop = false;
            if (st->page == SettingsPage::General && st->langDropdownOpen) {
                if (ptInF(pt, st->rcLangDropBox)) {
                    for (int i = 0; i < LG_COUNT + 1; ++i) {
                        if (ptInF(pt, st->rcLangItems[i])) {
                            applyChosenLanguage(st, (i == 0) ? LG_AUTO : (i - 1));
                            return 0;
                        }
                    }
                    return 0;
                }
                st->langDropdownOpen = false;
                st->hoverLangItem = -1;
                closedLangDrop = true;
                repaintNow(st);
            }
            SetFocus(hwnd);

            for (int i = 0; i < 5; ++i) {
                if (ptInF(pt, st->navRects[i])) {
                    switchPage(st, static_cast<SettingsPage>(i));
                    return 0;
                }
            }

            if (st->page == SettingsPage::General) {
                if (ptInF(pt, st->rcAutoSwitch)) {
                    bool next = !st->autoStart;
                    if (setAutoStartEnabled(next)) {
                        st->autoStart = next;
                        repaintNow(st);
                    }
                    return 0;
                }
                if (ptInF(pt, st->rcLangCombo)) {
                    if (!closedLangDrop) {
                        st->langDropdownOpen = true;
                        st->hoverLangItem = -1;
                        repaintNow(st);
                    }
                    return 0;
                }
                if (ptInF(pt, st->rcAutoSaveSwitch)) {
                    st->settings.autoSaveCollection = !st->settings.autoSaveCollection;
                    applyAndSaveSettings(st);
                    repaintNow(st);
                    return 0;
                }
                if (ptInF(pt, st->rcSmartSelSwitch)) {
                    st->settings.smartSelection = !st->settings.smartSelection;
                    applyAndSaveSettings(st);
                    repaintNow(st);
                    return 0;
                }
                if (ptInF(pt, st->rcOcrModePanel)) {
                    if (st->settings.ocrOverlayMode) {
                        st->settings.ocrOverlayMode = false;
                        applyAndSaveSettings(st);
                        repaintNow(st);
                    }
                    return 0;
                }
                if (ptInF(pt, st->rcOcrModeOverlay)) {
                    if (!st->settings.ocrOverlayMode) {
                        st->settings.ocrOverlayMode = true;
                        applyAndSaveSettings(st);
                        repaintNow(st);
                    }
                    return 0;
                }
            } else if (st->page == SettingsPage::Hotkeys) {
                // 右侧滚动条点击 / 拖动
                if (st->maxScrollY > 1.0f && st->rcScrollThumb.bottom > st->rcScrollThumb.top) {
                    D2D1_RECT_F hitTrack = D2D1::RectF(st->rcScrollTrack.left - 4.0f * st->dpi, st->rcScrollTrack.top,
                                                       st->rcScrollTrack.right + 4.0f * st->dpi, st->rcScrollTrack.bottom);
                    if (ptInF(pt, hitTrack)) {
                        if (pt.y < st->rcScrollThumb.top || pt.y > st->rcScrollThumb.bottom) {
                            float thumbLen = st->rcScrollThumb.bottom - st->rcScrollThumb.top;
                            float trackSpan = std::max(1.0f, (st->rcScrollTrack.bottom - st->rcScrollTrack.top) - thumbLen);
                            float frac = std::clamp((static_cast<float>(pt.y) - st->rcScrollTrack.top - thumbLen * 0.5f) / trackSpan, 0.0f, 1.0f);
                            st->scrollY = frac * st->maxScrollY;
                            computeLayout(st);
                        }
                        st->draggingScroll = true;
                        st->scrollDragStartY = static_cast<float>(pt.y);
                        st->scrollDragStartVal = st->scrollY;
                        SetCapture(hwnd);
                        repaintNow(st);
                        return 0;
                    }
                }
                if (ptInF(pt, st->rcHkViewport)) {
                    auto clearDupExcept = [&](int keepIdx, const HotkeySpec& val) {
                        if (val.empty()) return;
                        HotkeySpec* slots[6] = {
                            &st->settings.hkCapture, &st->settings.hkCanvas, &st->settings.hkCanvasPass,
                            &st->settings.hkRecord, &st->settings.hkPinClipboard, &st->settings.hkCollection
                        };
                        for (int i = 0; i < 6; ++i) {
                            if (i != keepIdx && *slots[i] == val) *slots[i] = {};
                        }
                    };
                    if (ptInF(pt, st->rcHkCapBox)) { beginRecording(st, 0); repaintNow(st); return 0; }
                    if (ptInF(pt, st->rcHkCanBox)) { beginRecording(st, 1); repaintNow(st); return 0; }
                    if (ptInF(pt, st->rcHkPassBox)) { beginRecording(st, 2); repaintNow(st); return 0; }
                    if (ptInF(pt, st->rcHkRecBox)) { beginRecording(st, 3); repaintNow(st); return 0; }
                    if (ptInF(pt, st->rcHkPinClipBox)) { beginRecording(st, 4); repaintNow(st); return 0; }
                    if (ptInF(pt, st->rcHkColBox)) { beginRecording(st, 5); repaintNow(st); return 0; }
                    if (ptInF(pt, st->rcHkCapReset)) {
                        cancelRecording(st);
                        st->settings.hkCapture = defaultCaptureHotkey();
                        clearDupExcept(0, st->settings.hkCapture);
                        applyAndSaveSettings(st);
                        repaintNow(st);
                        return 0;
                    }
                    if (ptInF(pt, st->rcHkCanReset)) {
                        cancelRecording(st);
                        st->settings.hkCanvas = defaultCanvasHotkey();
                        clearDupExcept(1, st->settings.hkCanvas);
                        applyAndSaveSettings(st);
                        repaintNow(st);
                        return 0;
                    }
                    if (ptInF(pt, st->rcHkPassReset)) {
                        cancelRecording(st);
                        st->settings.hkCanvasPass = defaultCanvasPassHotkey();
                        clearDupExcept(2, st->settings.hkCanvasPass);
                        applyAndSaveSettings(st);
                        repaintNow(st);
                        return 0;
                    }
                    if (ptInF(pt, st->rcHkRecReset)) {
                        cancelRecording(st);
                        st->settings.hkRecord = defaultRecordHotkey();
                        clearDupExcept(3, st->settings.hkRecord);
                        applyAndSaveSettings(st);
                        repaintNow(st);
                        return 0;
                    }
                    if (ptInF(pt, st->rcHkPinClipReset)) {
                        cancelRecording(st);
                        st->settings.hkPinClipboard = {};
                        applyAndSaveSettings(st);
                        repaintNow(st);
                        return 0;
                    }
                    if (ptInF(pt, st->rcHkColReset)) {
                        cancelRecording(st);
                        st->settings.hkCollection = {};
                        applyAndSaveSettings(st);
                        repaintNow(st);
                        return 0;
                    }
                    if (ptInF(pt, st->rcHkResetAll)) {
                        cancelRecording(st);
                        st->settings.hkCapture = defaultCaptureHotkey();
                        st->settings.hkCanvas = defaultCanvasHotkey();
                        st->settings.hkCanvasPass = defaultCanvasPassHotkey();
                        st->settings.hkRecord = defaultRecordHotkey();
                        st->settings.hkPinClipboard = {};
                        st->settings.hkCollection = {};
                        applyAndSaveSettings(st);
                        repaintNow(st);
                        return 0;
                    }
                }
                if (st->recordingSlot >= 0) {
                    cancelRecording(st);
                    repaintNow(st);
                }
            } else if (st->page == SettingsPage::Translate) {
                for (int i = 0; i < 4; ++i) {
                    if (ptInF(pt, st->rcTransProvBtns[i])) {
                        if (st->settings.translateProvider != i) {
                            st->settings.translateProvider = i;
                            if (i == TranslateBilibili) {
                                st->settings.translateBaseUrl = defaultTranslateBaseUrl(TranslateBilibili);
                                st->settings.translateModel = defaultTranslateModel(TranslateBilibili);
                            } else if (i == TranslateDoubao) {
                                st->settings.translateBaseUrl = defaultTranslateBaseUrl(TranslateDoubao);
                                if (st->settings.translateModel.empty() ||
                                    st->settings.translateModel == defaultTranslateModel(TranslateBilibili)) {
                                    st->settings.translateModel = defaultTranslateModel(TranslateDoubao);
                                }
                            } else if (i == TranslateCustom) {
                                if (st->settings.translateBaseUrl == defaultTranslateBaseUrl(TranslateBilibili) ||
                                    st->settings.translateBaseUrl == defaultTranslateBaseUrl(TranslateDoubao)) {
                                    st->settings.translateBaseUrl.clear();
                                    st->settings.translateModel.clear();
                                }
                            }
                            ++st->transTestSeq;
                            st->transTesting = false;
                            st->transTestMsg.clear();
                            syncTranslateEditTexts(st);
                            applyAndSaveSettings(st);
                            computeLayout(st);
                            repaintNow(st);
                        }
                        return 0;
                    }
                }
                if (st->settings.translateProvider != TranslateOffline && ptInF(pt, st->rcTransResetPrompt)) {
                    st->settings.translatePrompt.clear();
                    syncTranslateEditTexts(st);
                    applyAndSaveSettings(st);
                    repaintNow(st);
                    return 0;
                }
                if (st->settings.translateProvider != TranslateOffline &&
                    !st->transTesting && ptInF(pt, st->rcTransTestBtn)) {
                    st->transTesting = true;
                    st->transTestMsg.clear();
                    const uint32_t seq = ++st->transTestSeq;
                    AppSettings snap = st->settings;
                    HWND hTarget = hwnd;
                    repaintNow(st);
                    std::thread([hTarget, snap, seq]() {
                        auto* res = new TranslateBatchResult(
                            translateOnlineBatch(snap, { L"Hello, world!" }, L"en", L"zh"));
                        if (!PostMessageW(hTarget, WM_APP_TRANS_TEST_DONE, static_cast<WPARAM>(seq),
                                          reinterpret_cast<LPARAM>(res))) {
                            delete res;
                        }
                    }).detach();
                    return 0;
                }
            } else if (st->page == SettingsPage::Collection) {
                // 顶部分组胶囊、溢出更多(>>)与新建分组(+)
                for (const auto& gp : st->groupPills) {
                    if (!ptInF(pt, gp.rc)) continue;
                    if (gp.kind == 5) {
                        if (closedMenuKind != InlineMenuKind::OverflowGroups) {
                            showOverflowGroupsMenu(st, gp.rc);
                        }
                        return 0;
                    }
                    if (gp.kind == 4) {
                        if (st->settings.customGroups.size() >= kMaxCustomGroups) return 0;
                        std::wstring newName;
                        if (promptGroupName(st->hInst, hwnd, st->dpi, tr(StrId::GroupPromptNew), L"", newName)) {
                            addCustomGroupIfNew(st, newName);
                            st->activeGroupKind = 3;
                            st->activeCustomGroup = newName;
                            st->scrollY = 0.0f;
                            reloadCollectionEntries(st);
                            computeLayout(st);
                            repaintNow(st);
                        }
                        return 0;
                    }
                    st->activeGroupKind = gp.kind;
                    st->activeCustomGroup = (gp.kind == 3) ? gp.label : L"";
                    st->scrollY = 0.0f;
                    st->preview.hide();
                    reloadCollectionEntries(st);
                    computeLayout(st);
                    repaintNow(st);
                    return 0;
                }
                // 漏斗筛选开关
                if (ptInF(pt, st->rcFilterBtn)) {
                    st->filterBarOpen = !st->filterBarOpen;
                    st->preview.hide();
                    computeLayout(st);
                    repaintNow(st);
                    if (st->filterBarOpen && st->edtSearch) SetFocus(st->edtSearch);
                    return 0;
                }
                // 滚动条拖动
                if (st->rcScrollThumb.bottom > st->rcScrollThumb.top && ptInF(pt, st->rcScrollTrack)) {
                    st->draggingScroll = true;
                    st->scrollDragStartY = static_cast<float>(pt.y);
                    st->scrollDragStartVal = st->scrollY;
                    SetCapture(hwnd);
                    st->preview.hide();
                    repaintNow(st);
                    return 0;
                }
                // 时间筛选胶囊
                if (st->filterBarOpen) {
                    for (int i = 0; i < 4; ++i) {
                        if (ptInF(pt, st->rcTimePills[i])) {
                            if (st->timeFilter != i) {
                                st->timeFilter = i;
                                st->scrollY = 0.0f;
                                st->preview.hide();
                                reloadCollectionEntries(st);
                                computeLayout(st);
                                repaintNow(st);
                            }
                            return 0;
                        }
                    }
                    if (!st->searchQuery.empty() && ptInF(pt, st->rcSearchClear)) {
                        SetWindowTextW(st->edtSearch, L"");
                        return 0;
                    }
                }
                // 底部按钮
                if (ptInF(pt, st->rcOpenDir)) {
                    std::wstring dir = (std::filesystem::path(HistoryStore::instance().rootDir()) / L"images").wstring();
                    std::error_code ec;
                    std::filesystem::create_directories(dir, ec);
                    ShellExecuteW(nullptr, L"explore", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    return 0;
                }
                if (ptInF(pt, st->rcClearAll)) {
                    if (!st->entries.empty() &&
                        MessageBoxW(hwnd, tr(StrId::ConfirmClearAll), tr(StrId::AppName),
                                    MB_YESNO | MB_ICONQUESTION) == IDYES) {
                        st->preview.hide();
                        HistoryStore::instance().clearAll();
                        st->thumbCache.clear();
                        st->scrollY = 0.0f;
                        reloadCollectionEntries(st);
                        computeLayout(st);
                        repaintNow(st);
                    }
                    return 0;
                }
                // 卡片悬停操作（复制 / 贴图 / 分组 / 删除）与底部标签行（点击任意标签或 + 弹出「自定义标签」窗）
                if (ptInF(pt, st->rcGridViewport)) {
                    for (const auto& cl : st->cardLayouts) {
                        if (!ptInF(pt, cl.card)) continue;
                        if (ptInF(pt, cl.btnCopy))       { triggerCopyCard(st, cl.entryIdx); return 0; }
                        else if (ptInF(pt, cl.btnPin))   { triggerPinCard(st, cl.entryIdx); return 0; }
                        else if (ptInF(pt, cl.btnGroup)) {
                            if (closedMenuKind != InlineMenuKind::CardGroup ||
                                closedMenuEntryId != st->entries[cl.entryIdx].id) {
                                showCardGroupDropdown(st, cl.entryIdx, cl.btnGroup);
                            }
                            return 0;
                        }
                        else if (ptInF(pt, cl.btnDel))   { triggerDeleteCard(st, cl.entryIdx); return 0; }
                        else if (cl.rcMoreTag.right > cl.rcMoreTag.left && ptInF(pt, cl.rcMoreTag)) {
                            uint64_t id = st->entries[cl.entryIdx].id;
                            if (closedPopoverId != id) {
                                st->tagPopoverEntryId = id;
                                st->hoverTagPopoverIdx = -1;
                                st->preview.hide();
                                KillTimer(hwnd, kTimerPreview);
                                computeTagPopoverLayout(st);
                                repaintNow(st);
                            }
                            return 0;
                        } else if ((cl.rcAddTag.right > cl.rcAddTag.left && ptInF(pt, cl.rcAddTag)) ||
                                   (cl.rcSourceTag.right > cl.rcSourceTag.left && ptInF(pt, cl.rcSourceTag))) {
                            openTagModal(st, cl.entryIdx);
                            return 0;
                        } else {
                            for (const auto& chip : cl.tagChips) {
                                if (ptInF(pt, chip.rc)) {
                                    openTagModal(st, cl.entryIdx);
                                    return 0;
                                }
                            }
                        }
                        break;
                    }
                }
            } else if (st->page == SettingsPage::About) {
                if (ptInF(pt, st->rcAboutGithub)) {
                    ShellExecuteW(hwnd, L"open", L"https://github.com/lxiaoyang801-svg/YGShot",
                                  nullptr, nullptr, SW_SHOWNORMAL);
                    return 0;
                }
            }
            return 0;
        }
        break;

    case WM_CAPTURECHANGED:
        if (st && reinterpret_cast<HWND>(lp) != hwnd && st->draggingScroll) {
            st->draggingScroll = false;
            repaintNow(st);
        }
        return 0;

    case WM_LBUTTONUP:
        if (st && st->draggingScroll) {
            st->draggingScroll = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            repaintNow(st);
            return 0;
        }
        break;

    case WM_LBUTTONDBLCLK:
        if (st && st->tagModalOpen) return 0;
        if (st && st->page == SettingsPage::Collection) {
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            if (ptInF(pt, st->rcGridViewport)) {
                for (const auto& cl : st->cardLayouts) {
                    if (ptInF(pt, cl.thumb)) {
                        triggerCopyCard(st, cl.entryIdx);
                        return 0;
                    }
                }
            }
        }
        break;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (st) {
            if (st->recordingSlot >= 0) {
                // 录制态由临时低级键盘钩子 recKeyHookProc 统一处理（此处仅作钩子安装失败时的兜底）
                if (st->recKeyHook) return 0;
                UINT vk = static_cast<UINT>(wp);
                if (vk == VK_ESCAPE && st->recPeak.empty()) {
                    cancelRecording(st);
                    repaintNow(st);
                    return 0;
                }
                if ((vk == VK_DELETE || vk == VK_BACK) && st->recPeak.empty()) {
                    if (st->recordingSlot == 0) st->settings.hkCapture = {};
                    else if (st->recordingSlot == 1) st->settings.hkCanvas = {};
                    else if (st->recordingSlot == 2) st->settings.hkCanvasPass = {};
                    else st->settings.hkRecord = {};
                    cancelRecording(st);
                    applyAndSaveSettings(st);
                    repaintNow(st);
                    return 0;
                }
                if (appendKeyToHotkey(st->recPeak, vk)) {
                    if (st->recPeak.totalCount() >= 3) {
                        HotkeySpec picked = st->recPeak;
                        commitRecording(st, picked);
                    }
                    repaintNow(st);
                }
                return 0;
            }
            if (wp == VK_RETURN && st->tagModalOpen) {
                closeTagModal(st, true);
                return 0;
            }
            if (wp == VK_ESCAPE) {
                if (st->tagModalOpen) {
                    closeTagModal(st, false);
                    return 0;
                }
                if (st->menuKind != InlineMenuKind::None) {
                    closeInlineMenu(st);
                    repaintNow(st);
                    return 0;
                }
                if (st->langDropdownOpen) {
                    st->langDropdownOpen = false;
                    st->hoverLangItem = -1;
                    repaintNow(st);
                    return 0;
                }
                if (st->tagPopoverEntryId != 0) {
                    st->tagPopoverEntryId = 0;
                    st->hoverTagPopoverIdx = -1;
                    computeTagPopoverLayout(st);
                    repaintNow(st);
                    return 0;
                }
                DestroyWindow(hwnd);
                return 0;
            }
        }
        break;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (st && st->hwnd == hwnd) {
            KillTimer(hwnd, kTimerPreview);
            KillTimer(hwnd, kTimerCopyToast);
            cancelRecording(st);
            st->preview.destroy();
            st->thumbCache.clear();
            st->dynBrush.Reset();
            st->rt.Reset();
            if (st->edtTagInput && st->origTagEditProc) {
                SetWindowLongPtrW(st->edtTagInput, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(st->origTagEditProc));
                st->origTagEditProc = nullptr;
            }
            if (st->searchFont) { DeleteObject(st->searchFont); st->searchFont = nullptr; }
            if (st->searchBgBrush) { DeleteObject(st->searchBgBrush); st->searchBgBrush = nullptr; }
            auto onClosed = std::move(st->cb.onClosed);
            delete st;
            gSettingsWin = nullptr;
            trimWorkingSet();
            if (onClosed) onClosed();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

void showSettingsWindow(HINSTANCE hInst, HWND owner, SettingsPage initialPage,
                        const AppSettings& currentSettings, bool capHkOk, bool canHkOk, bool recHkOk,
                        bool pinClipHkOk, bool colHkOk,
                        SettingsWindowCallbacks cb) {
    if (gSettingsWin && gSettingsWin->hwnd && IsWindow(gSettingsWin->hwnd)) {
        gSettingsWin->settings = currentSettings;
        gSettingsWin->capHkOk = capHkOk;
        gSettingsWin->canHkOk = canHkOk;
        gSettingsWin->recHkOk = recHkOk;
        gSettingsWin->pinClipHkOk = pinClipHkOk;
        gSettingsWin->colHkOk = colHkOk;
        gSettingsWin->cb = std::move(cb);
        syncTranslateEditTexts(gSettingsWin);
        switchPage(gSettingsWin, initialPage);
        ShowWindow(gSettingsWin->hwnd, IsIconic(gSettingsWin->hwnd) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(gSettingsWin->hwnd);
        return;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = settingsWndProc;
    wc.hInstance = hInst;
    wc.hIcon = loadAppIconShared(hInst, false);
    wc.hIconSm = loadAppIconShared(hInst, true);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSettingsClass;
    RegisterClassExW(&wc);

    POINT cur{};
    GetCursorPos(&cur);
    float dpi = getDpiScaleForPoint(cur);
    int w = static_cast<int>(std::lround(780.0f * dpi));
    int h = static_cast<int>(std::lround(520.0f * dpi));
    HMONITOR mon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    RECT work = (mon && GetMonitorInfoW(mon, &mi)) ? mi.rcWork : RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    int x = work.left + (rectW(work) - w) / 2;
    int y = work.top + (rectH(work) - h) / 2;

    auto* st = new SettingsWinState();
    st->hInst = hInst;
    st->dpi = dpi;
    st->page = initialPage;
    st->settings = currentSettings;
    st->autoStart = isAutoStartEnabled();
    st->capHkOk = capHkOk;
    st->canHkOk = canHkOk;
    st->recHkOk = recHkOk;
    st->pinClipHkOk = pinClipHkOk;
    st->colHkOk = colHkOk;
    st->cb = std::move(cb);
    gSettingsWin = st;

    st->hwnd = CreateWindowExW(
        0, kSettingsClass, tr(StrId::SettingsTitle),
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        x, y, w, h, owner, nullptr, hInst, nullptr);
    if (!st->hwnd) {
        delete st;
        gSettingsWin = nullptr;
        return;
    }

    st->searchFont = CreateFontW(-static_cast<int>(std::lround(12.5f * dpi)), 0, 0, 0, FW_NORMAL,
                                 FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    st->searchBgBrush = CreateSolidBrush(RGB(255, 255, 255));
    st->edtSearch = CreateWindowExW(0, L"EDIT", L"",
                                    WS_CHILD | ES_AUTOHSCROLL,
                                    0, 0, 100, 22, st->hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_SEARCH_EDIT)), hInst, nullptr);
    if (st->edtSearch) {
        SendMessageW(st->edtSearch, WM_SETFONT, reinterpret_cast<WPARAM>(st->searchFont), FALSE);
        SendMessageW(st->edtSearch, 0x1501 /*EM_SETCUEBANNER*/, TRUE,
                     reinterpret_cast<LPARAM>(tr(StrId::SearchPlaceholder)));
    }
    st->edtTagInput = CreateWindowExW(0, L"EDIT", L"",
                                      WS_CHILD | ES_AUTOHSCROLL,
                                      0, 0, 100, 22, st->hwnd,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TAG_MODAL_EDIT)), hInst, nullptr);
    if (st->edtTagInput) {
        SendMessageW(st->edtTagInput, WM_SETFONT, reinterpret_cast<WPARAM>(st->searchFont), FALSE);
        SendMessageW(st->edtTagInput, EM_SETLIMITTEXT, static_cast<WPARAM>(kMaxTagLen + 2), 0);
        SendMessageW(st->edtTagInput, 0x1501 /*EM_SETCUEBANNER*/, TRUE,
                     reinterpret_cast<LPARAM>(tr(StrId::TagInputHint)));
        st->origTagEditProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(st->edtTagInput, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(tagEditSubProc)));
    }

    auto createTransEdit = [&](int id, DWORD extraStyle) -> HWND {
        HWND h = CreateWindowExW(0, L"EDIT", L"",
                                 WS_CHILD | extraStyle,
                                 0, 0, 100, 22, st->hwnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hInst, nullptr);
        if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(st->searchFont), FALSE);
        return h;
    };
    st->edtTransUrl = createTransEdit(IDC_TRANS_URL_EDIT, ES_AUTOHSCROLL);
    st->edtTransModel = createTransEdit(IDC_TRANS_MODEL_EDIT, ES_AUTOHSCROLL);
    st->edtTransKey = createTransEdit(IDC_TRANS_KEY_EDIT, ES_AUTOHSCROLL | ES_PASSWORD);
    st->edtTransPrompt = createTransEdit(IDC_TRANS_PROMPT_EDIT, ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL);
    syncTranslateEditTexts(st);

    RECT cli{};
    GetClientRect(st->hwnd, &cli);
    st->winW = rectW(cli);
    st->winH = rectH(cli);

    if (initialPage == SettingsPage::Collection) {
        reloadCollectionEntries(st);
    }
    computeLayout(st);

    ShowWindow(st->hwnd, SW_SHOW);
    UpdateWindow(st->hwnd);
    SetForegroundWindow(st->hwnd);
}

bool isSettingsWindowOpen() {
    return gSettingsWin && gSettingsWin->hwnd && IsWindow(gSettingsWin->hwnd);
}

void refreshSettingsCollectionIfOpen() {
    if (!gSettingsWin || !gSettingsWin->hwnd || !IsWindow(gSettingsWin->hwnd)) return;
    if (gSettingsWin->page == SettingsPage::Collection) {
        reloadCollectionEntries(gSettingsWin);
        computeLayout(gSettingsWin);
        InvalidateRect(gSettingsWin->hwnd, nullptr, FALSE);
    }
}

void closeSettingsWindow() {
    if (gSettingsWin && gSettingsWin->hwnd && IsWindow(gSettingsWin->hwnd)) {
        DestroyWindow(gSettingsWin->hwnd);
    }
}

} // namespace yg
