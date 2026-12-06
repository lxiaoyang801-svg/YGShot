#include "common.h"
#include "overlay.h"
#include "pin.h"
#include "tray.h"
#include "ocr_worker.h"
#include "ocr_panel.h"
#include "translate_worker.h"
#include "scroll_capture.h"
#include "history.h"
#include "lang.h"
#include "settings.h"
#include "settings_window.h"
#include "qr_scanner.h"
#include "presenter.h"
#include "dxgi_capture.h"
#include "selection_region.h"
#include <cstdio>

namespace {

constexpr wchar_t kHostClass[] = L"YGShot_MessageHost";
constexpr UINT_PTR kTimerTrayRetry = 1002;
constexpr UINT_PTR kTimerIdleReclaim = 1003;
constexpr UINT kIdleReclaimMs = 30000; // 全部交互窗口关闭后 30 秒自动深度释放 GPU/抓屏/UIA 资源

int runCaptureBenchCli() {
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    LARGE_INTEGER freq{}, t0{}, t1{};
    QueryPerformanceFrequency(&freq);
    auto toMs = [&](LARGE_INTEGER a, LARGE_INTEGER b) -> double {
        return static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
    };

    RECT rc{};
    yg::ImageBuffer img;
    double gdiSum = 0.0;
    bool gdiOk = true;
    for (int i = 0; i < 5; ++i) {
        QueryPerformanceCounter(&t0);
        gdiOk = gdiOk && yg::captureVirtualScreenGdi(rc, img);
        QueryPerformanceCounter(&t1);
        gdiSum += toMs(t0, t1);
    }

    yg::DxgiCapturer::instance().warmup();
    double dxgiSum = 0.0;
    int dxgiOkCnt = 0;
    for (int i = 0; i < 5; ++i) {
        QueryPerformanceCounter(&t0);
        if (yg::DxgiCapturer::instance().captureVirtualScreen(rc, img, false)) {
            ++dxgiOkCnt;
        }
        QueryPerformanceCounter(&t1);
        dxgiSum += toMs(t0, t1);
    }

    yg::DxgiCapturer::instance().release();
    yg::gfx().release();
    if (SUCCEEDED(comHr)) CoUninitialize();

    char out[256]{};
    snprintf(out, sizeof(out), "BENCH %dx%d | GDI_ok=%d avg=%.2fms | DXGI_ok=%d/5 avg=%.2fms\r\n",
             yg::rectW(rc), yg::rectH(rc), gdiOk ? 1 : 0, gdiSum / 5.0,
             dxgiOkCnt, dxgiSum / 5.0);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hOut || hOut == INVALID_HANDLE_VALUE) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        }
    }
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hOut, out, static_cast<DWORD>(strlen(out)), &written, nullptr);
    }
    OutputDebugStringA(out);
    return (gdiOk && dxgiOkCnt > 0) ? 0 : 1;
}

struct AppState {
    HINSTANCE hInst = nullptr;
    HWND hostHwnd = nullptr;
    bool autoQuit = false;
    bool exiting = false;
    yg::AppSettings settings;
    bool capHkOk = true;
    bool canHkOk = true;
    bool hotkeysSuspended = false;
    HHOOK hkKeyHook = nullptr;
    HHOOK hkMouseHook = nullptr;
    yg::HotkeyHookMatcher hkMatcher;
    UINT wmTaskbarCreated = 0;
    int trayRetryLeft = 0;
    yg::TrayManager tray;
    yg::OverlayWindow overlay;
    yg::ScrollCaptureSession scroll;
    yg::PresenterSession presenter;
    yg::PinManager pins;
};

AppState* gApp = nullptr;

LRESULT CALLBACK globalHkKeyProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gApp && !gApp->hotkeysSuspended && !gApp->autoQuit && gApp->hostHwnd) {
        const auto* ks = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        yg::HotkeySpec specs[2] = { gApp->settings.hkCapture, gApp->settings.hkCanvas };
        bool block = false;
        int hit = gApp->hkMatcher.onKeyEvent(wp, ks->vkCode, specs, 2, block);
        if (hit == 0) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_CAPTURE, 0);
        } else if (hit == 1) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_PRESENTER, 0);
        }
        if (block) return 1;
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

LRESULT CALLBACK globalHkMouseProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gApp && !gApp->hotkeysSuspended && !gApp->autoQuit && gApp->hostHwnd) {
        yg::HotkeySpec specs[2] = { gApp->settings.hkCapture, gApp->settings.hkCanvas };
        bool block = false;
        int hit = gApp->hkMatcher.onMouseEvent(wp, specs, 2, block);
        if (hit == 0) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_CAPTURE, 0);
        } else if (hit == 1) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_PRESENTER, 0);
        }
        if (block) return 1;
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void unregisterGlobalHotkeys() {
    if (!gApp || !gApp->hostHwnd || gApp->autoQuit) return;
    UnregisterHotKey(gApp->hostHwnd, yg::HOTKEY_CAPTURE);
    UnregisterHotKey(gApp->hostHwnd, yg::HOTKEY_PRESENTER);
    if (gApp->hkKeyHook)   { UnhookWindowsHookEx(gApp->hkKeyHook);   gApp->hkKeyHook = nullptr; }
    if (gApp->hkMouseHook) { UnhookWindowsHookEx(gApp->hkMouseHook); gApp->hkMouseHook = nullptr; }
    gApp->hkMatcher.reset();
}

void registerGlobalHotkeys(bool notifyConflict) {
    if (!gApp || !gApp->hostHwnd || gApp->autoQuit) return;
    unregisterGlobalHotkeys();

    gApp->capHkOk = true;
    gApp->canHkOk = true;
    bool needKeyHook = false;
    bool needMouseHook = false;
    if (!gApp->hotkeysSuspended) {
        const auto& cap = gApp->settings.hkCapture;
        if (!cap.empty()) {
            if (cap.canUseRegisterHotKey()) {
                gApp->capHkOk = RegisterHotKey(gApp->hostHwnd, yg::HOTKEY_CAPTURE, cap.mods, cap.vk) != FALSE;
            } else {
                if (cap.hasMouse()) needMouseHook = true;
                else                needKeyHook = true;
            }
        }
        const auto& can = gApp->settings.hkCanvas;
        if (!can.empty()) {
            if (can.canUseRegisterHotKey()) {
                gApp->canHkOk = RegisterHotKey(gApp->hostHwnd, yg::HOTKEY_PRESENTER, can.mods, can.vk) != FALSE;
            } else {
                if (can.hasMouse()) needMouseHook = true;
                else                needKeyHook = true;
            }
        }
        if (needKeyHook) {
            gApp->hkKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, globalHkKeyProc, gApp->hInst, 0);
        }
        if (needMouseHook) {
            gApp->hkMouseHook = SetWindowsHookExW(WH_MOUSE_LL, globalHkMouseProc, gApp->hInst, 0);
        }
        if (needKeyHook && !gApp->hkKeyHook) {
            if (!cap.empty() && !cap.canUseRegisterHotKey() && !cap.hasMouse()) gApp->capHkOk = false;
            if (!can.empty() && !can.canUseRegisterHotKey() && !can.hasMouse()) gApp->canHkOk = false;
        }
        if (needMouseHook && !gApp->hkMouseHook) {
            if (!cap.empty() && cap.hasMouse()) gApp->capHkOk = false;
            if (!can.empty() && can.hasMouse()) gApp->canHkOk = false;
        }
    }

    std::wstring capStr = yg::formatHotkey(gApp->settings.hkCapture);
    std::wstring canStr = yg::formatHotkey(gApp->settings.hkCanvas);
    gApp->tray.updateTip(capStr, canStr);

    if (notifyConflict) {
        if (!gApp->capHkOk) {
            wchar_t buf[256]{};
            swprintf_s(buf, yg::tr(yg::StrId::HotkeyBusyCapture), capStr.c_str());
            gApp->tray.showBalloon(yg::tr(yg::StrId::AppName), buf);
        } else if (!gApp->canHkOk) {
            wchar_t buf[256]{};
            swprintf_s(buf, yg::tr(yg::StrId::HotkeyBusyCanvas), canStr.c_str());
            gApp->tray.showBalloon(yg::tr(yg::StrId::AppName), buf);
        }
    }
}

bool isAppCompletelyIdle() {
    if (!gApp) return false;
    return !gApp->overlay.isOpen()
        && !gApp->scroll.isActive()
        && !gApp->presenter.isActive()
        && !gApp->pins.hasAny()
        && !yg::isOcrResultPanelOpen()
        && !yg::isSettingsWindowOpen();
}

void cancelIdleReclaim() {
    if (!gApp || !gApp->hostHwnd) return;
    KillTimer(gApp->hostHwnd, kTimerIdleReclaim);
}

void scheduleIdleReclaim() {
    if (!gApp || gApp->exiting || gApp->autoQuit || !gApp->hostHwnd) return;
    if (!isAppCompletelyIdle()) return;
    SetTimer(gApp->hostHwnd, kTimerIdleReclaim, kIdleReclaimMs, nullptr);
}

void performIdleReclaim() {
    if (!gApp || gApp->exiting || !gApp->hostHwnd) return;
    if (!isAppCompletelyIdle()) {
        // 若仅剩独立 OCR/翻译结果面板打开，保留定时器等待其关闭；其他窗口关闭时均会主动重新调度
        if (yg::isOcrResultPanelOpen()) return;
        KillTimer(gApp->hostHwnd, kTimerIdleReclaim);
        return;
    }
    KillTimer(gApp->hostHwnd, kTimerIdleReclaim);
    // 深度释放全屏 RenderTarget、UIA 后台线程、DXGI 整屏缓冲与 D3D11 设备，再收缩工作集
    gApp->overlay.releaseIdleResources();
    yg::DxgiCapturer::instance().release();
    yg::trimWorkingSet();
}

void openSettingsCenter(yg::SettingsPage page) {
    if (!gApp) return;
    cancelIdleReclaim();
    yg::SettingsWindowCallbacks scb;
    scb.onApplySettings = [](const yg::AppSettings& s, bool& outCapOk, bool& outCanOk) {
        if (!gApp) return;
        gApp->settings = s;
        yg::setActiveAppSettings(s);
        yg::langInitFromCode(s.langCode);
        registerGlobalHotkeys(false);
        gApp->presenter.setPassHotkey(s.hkCanvasPass);
        outCapOk = gApp->capHkOk;
        outCanOk = gApp->canHkOk;
    };
    scb.onSuspendHotkeys = [](bool suspend) {
        if (!gApp) return;
        gApp->hotkeysSuspended = suspend;
        gApp->presenter.setPassHotkeySuspended(suspend);
        if (suspend) unregisterGlobalHotkeys();
        else registerGlobalHotkeys(false);
    };
    scb.onPin = [](const yg::ImageBuffer& img, POINT screenPos) {
        if (!gApp) return;
        cancelIdleReclaim();
        gApp->pins.createPin(gApp->hInst, img, screenPos, [](const wchar_t* t, const wchar_t* b) {
            if (gApp) gApp->tray.showBalloon(t, b);
        });
    };
    scb.onNotify = [](const wchar_t* t, const wchar_t* b) {
        if (gApp) gApp->tray.showBalloon(t, b);
    };
    scb.onClosed = []() {
        scheduleIdleReclaim();
    };
    yg::showSettingsWindow(gApp->hInst, gApp->hostHwnd, page,
                           gApp->settings, gApp->capHkOk, gApp->canHkOk, std::move(scb));
}

void togglePresenterSession() {
    if (!gApp) return;
    if (gApp->presenter.isActive()) {
        gApp->presenter.stop();
        return;
    }
    if (gApp->overlay.isOpen()) gApp->overlay.close();
    if (gApp->scroll.isActive()) gApp->scroll.cancel();
    cancelIdleReclaim();
    gApp->presenter.start(gApp->hInst, gApp->settings.hkCanvasPass, []() {
        yg::trimWorkingSet();
        scheduleIdleReclaim();
    });
}

void openHistoryPanel() {
    openSettingsCenter(yg::SettingsPage::Collection);
}

void startScrollSession(RECT screenRc) {
    if (!gApp) return;
    cancelIdleReclaim();
    yg::ScrollCallbacks scb;
    scb.onPin = [](const yg::ImageBuffer& img, POINT screenPos) {
        if (!gApp) return;
        cancelIdleReclaim();
        gApp->pins.createPin(gApp->hInst, img, screenPos, [](const wchar_t* t, const wchar_t* b) {
            if (gApp) gApp->tray.showBalloon(t, b);
        });
    };
    scb.onRecordHistory = [](const yg::ImageBuffer& img, const std::wstring& tag) {
        if (!gApp || !gApp->settings.autoSaveCollection) return;
        HWND host = gApp->hostHwnd;
        yg::HistoryStore::instance().recordAsync(img, tag, L"", L"", [host](uint64_t id) {
            if (id && host) PostMessageW(host, yg::WM_HISTORY_REFRESH, 0, 0);
        });
    };
    scb.onNotify = [](const wchar_t* t, const wchar_t* b) {
        if (gApp) gApp->tray.showBalloon(t, b);
    };
    scb.onClosed = []() {
        if (!gApp) return;
        if (gApp->autoQuit && !gApp->pins.hasAny()) {
            PostQuitMessage(0);
            return;
        }
        yg::trimWorkingSet();
        scheduleIdleReclaim();
    };
    gApp->scroll.start(gApp->hInst, gApp->hostHwnd, screenRc, std::move(scb));
}

void startCaptureSession() {
    if (!gApp || gApp->overlay.isOpen()) return;
    if (gApp->scroll.isActive()) gApp->scroll.cancel();
    if (gApp->presenter.isActive()) gApp->presenter.stop();
    cancelIdleReclaim();
    yg::OverlayCallbacks cb;
    cb.onPin = [](const yg::ImageBuffer& img, POINT screenPos) {
        if (!gApp) return;
        cancelIdleReclaim();
        gApp->pins.createPin(gApp->hInst, img, screenPos, [](const wchar_t* t, const wchar_t* b) {
            if (gApp) gApp->tray.showBalloon(t, b);
        });
    };
    cb.onStartScroll = [](RECT screenRc) {
        startScrollSession(screenRc);
    };
    cb.onRecordHistory = [](const yg::ImageBuffer& img, const std::wstring& tag,
                            const std::wstring& ocrText, const std::wstring& transText) {
        if (!gApp || !gApp->settings.autoSaveCollection) return;
        HWND host = gApp->hostHwnd;
        yg::HistoryStore::instance().recordAsync(img, tag, ocrText, transText, [host](uint64_t id) {
            if (id && host) PostMessageW(host, yg::WM_HISTORY_REFRESH, 0, 0);
        });
    };
    cb.onNotify = [](const wchar_t* t, const wchar_t* b) {
        if (gApp) gApp->tray.showBalloon(t, b);
    };
    cb.onClosed = []() {
        if (!gApp) return;
        if (gApp->autoQuit && !gApp->pins.hasAny() && !gApp->scroll.isActive()) {
            PostQuitMessage(0);
            return;
        }
        yg::trimWorkingSet();
        scheduleIdleReclaim();
    };
    gApp->overlay.start(gApp->hInst, gApp->hostHwnd, std::move(cb));
}

void pinFromClipboard() {
    if (!gApp) return;
    yg::ImageBuffer img;
    if (!yg::readClipboardImageOrText(img)) {
        gApp->tray.showBalloon(yg::kAppName, yg::tr(yg::StrId::ClipboardEmptyHint));
        return;
    }
    cancelIdleReclaim();
    POINT cur{};
    GetCursorPos(&cur);
    gApp->pins.createPin(gApp->hInst, img, cur, [](const wchar_t* t, const wchar_t* b) {
        if (gApp) gApp->tray.showBalloon(t, b);
    });
}

LRESULT CALLBACK hostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    // 资源管理器（explorer.exe）重启后会广播 TaskbarCreated，立即重建托盘图标（若托盘未就绪则短时重试）
    if (gApp && !gApp->autoQuit && gApp->wmTaskbarCreated != 0 && msg == gApp->wmTaskbarCreated) {
        if (gApp->tray.readd()) {
            gApp->trayRetryLeft = 0;
            KillTimer(hwnd, kTimerTrayRetry);
        } else {
            gApp->trayRetryLeft = 12;
            SetTimer(hwnd, kTimerTrayRetry, 500, nullptr);
        }
        return 0;
    }

    switch (msg) {
    case WM_HOTKEY:
        if (wp == yg::HOTKEY_CAPTURE) {
            if (gApp && gApp->overlay.isOpen()) {
                gApp->overlay.triggerAddRegionByHotkey();
            } else {
                startCaptureSession();
            }
        } else if (wp == yg::HOTKEY_PIN_CLIPBOARD) {
            pinFromClipboard();
        } else if (wp == yg::HOTKEY_TOGGLE_PINS) {
            if (gApp) gApp->pins.toggleAllVisible();
        } else if (wp == yg::HOTKEY_HISTORY) {
            openHistoryPanel();
        } else if (wp == yg::HOTKEY_PRESENTER) {
            togglePresenterSession();
        }
        return 0;

    case yg::WM_START_CAPTURE:
        startCaptureSession();
        return 0;

    case yg::WM_PIN_CLIPBOARD:
        pinFromClipboard();
        return 0;

    case yg::WM_HISTORY_REFRESH:
        yg::refreshSettingsCollectionIfOpen();
        return 0;

    case yg::WM_ASYNC_NOTIFY: {
        auto* text = reinterpret_cast<std::wstring*>(lp);
        if (text) {
            if (gApp) gApp->tray.showBalloon(yg::kAppName, text->c_str());
            delete text;
        }
        return 0;
    }

    case yg::WM_TRAY_ICON:
        if (!gApp) return 0;
        if (lp == WM_LBUTTONDBLCLK) {
            startCaptureSession();
        } else if (lp == WM_RBUTTONUP) {
            gApp->tray.showContextMenu(hwnd, gApp->pins.hasAny(), gApp->pins.isHidden(),
                                       gApp->pins.hasClickThrough(),
                                       yg::formatHotkey(gApp->settings.hkCapture),
                                       yg::formatHotkey(gApp->settings.hkCanvas));
        }
        return 0;

    case WM_COMMAND:
        if (!gApp) return 0;
        switch (LOWORD(wp)) {
        case yg::IDM_TRAY_CAPTURE:        startCaptureSession(); break;
        case yg::IDM_TRAY_PRESENTER:      togglePresenterSession(); break;
        case yg::IDM_TRAY_PIN_CLIPBOARD:  pinFromClipboard(); break;
        case yg::IDM_TRAY_HISTORY:        openHistoryPanel(); break;
        case yg::IDM_TRAY_TOGGLE_PINS:    gApp->pins.toggleAllVisible(); break;
        case yg::IDM_TRAY_UNTHROUGH_PINS: gApp->pins.disableAllClickThrough(); break;
        case yg::IDM_TRAY_CLOSE_ALL_PINS: gApp->pins.closeAll(); break;
        case yg::IDM_TRAY_SETTINGS:       openSettingsCenter(yg::SettingsPage::General); break;
        case yg::IDM_TRAY_EXIT:           PostQuitMessage(0); break;
        }
        return 0;

    case WM_TIMER:
        if (wp == kTimerIdleReclaim) {
            performIdleReclaim();
        } else if (wp == kTimerTrayRetry && gApp && !gApp->autoQuit) {
            if (gApp->tray.readd() || --gApp->trayRetryLeft <= 0) {
                gApp->trayRetryLeft = 0;
                KillTimer(hwnd, kTimerTrayRetry);
            }
        }
        return 0;

    case WM_DISPLAYCHANGE:
        yg::DxgiCapturer::instance().release();
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kTimerIdleReclaim);
        KillTimer(hwnd, kTimerTrayRetry);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR cmdLine, int) {
    std::wstring args = cmdLine ? cmdLine : L"";

    // 短生命周期 AI Worker 入口（单 EXE 自我拉起模式，不走单实例互斥锁）
    if (args.find(L"--worker=ocr") != std::wstring::npos) {
        return yg::runOcrWorkerMain(args);
    }
    if (args.find(L"--worker=translate") != std::wstring::npos) {
        return yg::runTranslateWorkerMain(args);
    }
    if (args.find(L"--ocr-file=") != std::wstring::npos) {
        return yg::runOcrFileCli(args);
    }
    if (args.find(L"--translate-test=") != std::wstring::npos) {
        return yg::runTranslateTestCli(args);
    }
    if (args.find(L"--scroll-test") != std::wstring::npos) {
        return yg::runScrollSelfTestCli();
    }
    if (args.find(L"--history-test") != std::wstring::npos) {
        return yg::runHistorySelfTestCli();
    }
    if (args.find(L"--qr-test=") != std::wstring::npos) {
        return yg::runQrSelfTestCli(args);
    }
    if (args.find(L"--region-test") != std::wstring::npos) {
        return yg::runRegionSelfTestCli();
    }
    if (args.find(L"--bench-capture") != std::wstring::npos) {
        return runCaptureBenchCli();
    }

    // 单实例检查：重复启动直接唤起已有实例开始截图
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, yg::kMutexName);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(kHostClass, nullptr)) {
            if (args.find(L"--enter=pin") != std::wstring::npos) {
                PostMessageW(existing, yg::WM_PIN_CLIPBOARD, 0, 0);
            } else {
                PostMessageW(existing, yg::WM_START_CAPTURE, 0, 0);
            }
        }
        CloseHandle(hMutex);
        return 0;
    }

    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    AppState app;
    app.hInst = hInst;
    app.autoQuit = (args.find(L"--auto-quit") != std::wstring::npos);
    app.settings = yg::loadAppSettings();
    yg::setActiveAppSettings(app.settings);
    yg::langInitFromCode(app.settings.langCode);
    gApp = &app;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = hostWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kHostClass;
    RegisterClassExW(&wc);

    app.hostHwnd = CreateWindowExW(0, kHostClass, yg::kAppName, 0, 0, 0, 0, 0,
                                   nullptr, nullptr, hInst, nullptr);
    if (!app.hostHwnd) {
        if (SUCCEEDED(comHr)) CoUninitialize();
        if (hMutex) CloseHandle(hMutex);
        return 1;
    }

    app.wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (app.wmTaskbarCreated != 0) {
        // 放行 UIPI 过滤，确保即使以管理员权限运行也能收到 explorer.exe 重启广播
        ChangeWindowMessageFilterEx(app.hostHwnd, app.wmTaskbarCreated, MSGFLT_ALLOW, nullptr);
    }

    app.pins.setOnAllClosed([]() {
        scheduleIdleReclaim();
    });

    if (!app.autoQuit) {
        if (!app.tray.init(app.hostHwnd)) {
            app.trayRetryLeft = 12;
            SetTimer(app.hostHwnd, kTimerTrayRetry, 500, nullptr);
        }
        registerGlobalHotkeys(true);
    }

    if (args.find(L"--enter=pin") != std::wstring::npos) {
        PostMessageW(app.hostHwnd, yg::WM_PIN_CLIPBOARD, 0, 0);
    } else if (app.autoQuit || args.find(L"--enter=capture") != std::wstring::npos) {
        PostMessageW(app.hostHwnd, yg::WM_START_CAPTURE, 0, 0);
    }

    // 空闲待机前修剪工作集，最小化常驻物理内存
    yg::trimWorkingSet();

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    app.exiting = true;
    app.pins.setOnAllClosed(nullptr);
    KillTimer(app.hostHwnd, kTimerIdleReclaim);
    yg::closeOcrResultPanel();
    yg::closeSettingsWindow();
    yg::OcrClient::instance().shutdownWorker();
    yg::TranslateClient::instance().shutdownWorker();
    app.presenter.stop();
    app.scroll.cancel();
    app.overlay.destroy();
    app.pins.closeAll();
    if (!app.autoQuit) {
        unregisterGlobalHotkeys();
        app.tray.shutdown();
    }
    DestroyWindow(app.hostHwnd);
    // 排空后台异步保存与收藏夹落盘队列（在 DestroyWindow 之后，未消费的异步通知会被后台线程自动释放）
    yg::flushBackgroundIo();
    yg::DxgiCapturer::instance().release();
    yg::gfx().release();
    gApp = nullptr;

    if (SUCCEEDED(comHr)) CoUninitialize();
    if (hMutex) CloseHandle(hMutex);
    return 0;
}
