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
#include "recorder_ui.h"
#include "screen_recorder.h"
#include "video_editor.h"
#include "export_bench.h"
#include "mp4_segment_writer.h"
#include "mp4_remux.h"
#include "export_project.h"
#include "gpu_compositor.h"
#include <shlobj.h>
#include <cstdio>
#include <cstdlib>

namespace {

constexpr wchar_t kHostClass[] = L"YGShot_MessageHost";
constexpr UINT_PTR kTimerTrayRetry = 1002;
constexpr UINT_PTR kTimerIdleReclaim = 1003;
constexpr UINT kIdleReclaimMs = 30000; // 全部交互窗口关闭后 30 秒自动深度释放 GPU/抓屏/UIA 资源

// 崩溃诊断：把异常码与出错模块追加写入 exe 同目录的 YGShot.crash.log。
// 只记录、不接管——仍返回 CONTINUE_SEARCH 交给系统默认处理，程序原有崩溃行为不变。
LONG WINAPI crashDiagnosticFilter(EXCEPTION_POINTERS* info) {
    if (!info || !info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD* rec = info->ExceptionRecord;

    // 只在栈上操作：崩溃时堆可能已损坏，不能 new / 不能用 std 容器
    wchar_t moduleName[MAX_PATH * 2] = L"";
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(rec->ExceptionAddress), &mod) && mod) {
        GetModuleFileNameW(mod, moduleName, ARRAYSIZE(moduleName));
    }

    wchar_t exePath[MAX_PATH * 2] = L"";
    GetModuleFileNameW(nullptr, exePath, ARRAYSIZE(exePath));
    wchar_t* dot = wcsrchr(exePath, L'.');
    if (dot) *dot = L'\0';
    wchar_t logPath[MAX_PATH * 2 + 16] = L"";
    if (swprintf_s(logPath, L"%s.crash.log", exePath) <= 0) return EXCEPTION_CONTINUE_SEARCH;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t line[1024];
    if (wsprintfW(line, L"[%04u-%02u-%02u %02u:%02u:%02u] code=0x%08X addr=%p module=%s\r\n",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                  rec->ExceptionCode, rec->ExceptionAddress,
                  moduleName[0] ? moduleName : L"(unknown)") <= 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const bool newlyCreated = GetFileAttributesW(logPath) == INVALID_FILE_ATTRIBUTES;
    HANDLE hf = CreateFileW(logPath, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        if (newlyCreated) {
            const wchar_t bom = 0xFEFF; // UTF-16LE BOM，记事本直接可读
            WriteFile(hf, &bom, sizeof(bom), &written, nullptr);
        }
        WriteFile(hf, line, static_cast<DWORD>(wcslen(line) * sizeof(wchar_t)), &written, nullptr);
        CloseHandle(hf);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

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
    bool recHkOk = true;
    bool pinClipHkOk = true;
    bool colHkOk = true;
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
    yg::RecorderSession recorder;
    yg::VideoEditorWindow videoEditor;
    yg::PinManager pins;
};

AppState* gApp = nullptr;

LRESULT CALLBACK globalHkKeyProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gApp && !gApp->hotkeysSuspended && !gApp->autoQuit && gApp->hostHwnd) {
        const auto* ks = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        yg::HotkeySpec specs[5] = {
            gApp->settings.hkCapture, gApp->settings.hkCanvas, gApp->settings.hkRecord,
            gApp->settings.hkPinClipboard, gApp->settings.hkCollection
        };
        bool block = false;
        int hit = gApp->hkMatcher.onKeyEvent(wp, ks->vkCode, specs, 5, block);
        if (hit == 0) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_CAPTURE, 0);
        } else if (hit == 1) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_PRESENTER, 0);
        } else if (hit == 2) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_RECORD, 0);
        } else if (hit == 3) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_PIN_CLIPBOARD, 0);
        } else if (hit == 4) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_HISTORY, 0);
        }
        if (block) return 1;
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

LRESULT CALLBACK globalHkMouseProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HC_ACTION && gApp && !gApp->hotkeysSuspended && !gApp->autoQuit && gApp->hostHwnd) {
        yg::HotkeySpec specs[5] = {
            gApp->settings.hkCapture, gApp->settings.hkCanvas, gApp->settings.hkRecord,
            gApp->settings.hkPinClipboard, gApp->settings.hkCollection
        };
        bool block = false;
        int hit = gApp->hkMatcher.onMouseEvent(wp, specs, 5, block);
        if (hit == 0) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_CAPTURE, 0);
        } else if (hit == 1) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_PRESENTER, 0);
        } else if (hit == 2) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_RECORD, 0);
        } else if (hit == 3) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_PIN_CLIPBOARD, 0);
        } else if (hit == 4) {
            PostMessageW(gApp->hostHwnd, WM_HOTKEY, yg::HOTKEY_HISTORY, 0);
        }
        if (block) return 1;
    }
    return CallNextHookEx(nullptr, nCode, wp, lp);
}

void unregisterGlobalHotkeys() {
    if (!gApp || !gApp->hostHwnd || gApp->autoQuit) return;
    UnregisterHotKey(gApp->hostHwnd, yg::HOTKEY_CAPTURE);
    UnregisterHotKey(gApp->hostHwnd, yg::HOTKEY_PRESENTER);
    UnregisterHotKey(gApp->hostHwnd, yg::HOTKEY_RECORD);
    UnregisterHotKey(gApp->hostHwnd, yg::HOTKEY_PIN_CLIPBOARD);
    UnregisterHotKey(gApp->hostHwnd, yg::HOTKEY_HISTORY);
    if (gApp->hkKeyHook)   { UnhookWindowsHookEx(gApp->hkKeyHook);   gApp->hkKeyHook = nullptr; }
    if (gApp->hkMouseHook) { UnhookWindowsHookEx(gApp->hkMouseHook); gApp->hkMouseHook = nullptr; }
    gApp->hkMatcher.reset();
}

void registerGlobalHotkeys(bool notifyConflict) {
    if (!gApp || !gApp->hostHwnd || gApp->autoQuit) return;
    unregisterGlobalHotkeys();

    gApp->capHkOk = true;
    gApp->canHkOk = true;
    gApp->recHkOk = true;
    gApp->pinClipHkOk = true;
    gApp->colHkOk = true;
    bool needKeyHook = false;
    bool needMouseHook = false;
    if (!gApp->hotkeysSuspended) {
        auto regOne = [&](const yg::HotkeySpec& hk, int id, bool& okFlag) {
            if (hk.empty()) return;
            if (hk.canUseRegisterHotKey()) {
                okFlag = RegisterHotKey(gApp->hostHwnd, id, hk.mods, hk.vk) != FALSE;
            } else {
                if (hk.hasMouse()) needMouseHook = true;
                else               needKeyHook = true;
            }
        };
        const auto& cap = gApp->settings.hkCapture;
        const auto& can = gApp->settings.hkCanvas;
        const auto& rec = gApp->settings.hkRecord;
        const auto& pinClip = gApp->settings.hkPinClipboard;
        const auto& col = gApp->settings.hkCollection;
        regOne(cap, yg::HOTKEY_CAPTURE, gApp->capHkOk);
        regOne(can, yg::HOTKEY_PRESENTER, gApp->canHkOk);
        regOne(rec, yg::HOTKEY_RECORD, gApp->recHkOk);
        regOne(pinClip, yg::HOTKEY_PIN_CLIPBOARD, gApp->pinClipHkOk);
        regOne(col, yg::HOTKEY_HISTORY, gApp->colHkOk);
        if (needKeyHook) {
            gApp->hkKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, globalHkKeyProc, gApp->hInst, 0);
        }
        if (needMouseHook) {
            gApp->hkMouseHook = SetWindowsHookExW(WH_MOUSE_LL, globalHkMouseProc, gApp->hInst, 0);
        }
        if (needKeyHook && !gApp->hkKeyHook) {
            if (!cap.empty() && !cap.canUseRegisterHotKey() && !cap.hasMouse()) gApp->capHkOk = false;
            if (!can.empty() && !can.canUseRegisterHotKey() && !can.hasMouse()) gApp->canHkOk = false;
            if (!rec.empty() && !rec.canUseRegisterHotKey() && !rec.hasMouse()) gApp->recHkOk = false;
            if (!pinClip.empty() && !pinClip.canUseRegisterHotKey() && !pinClip.hasMouse()) gApp->pinClipHkOk = false;
            if (!col.empty() && !col.canUseRegisterHotKey() && !col.hasMouse()) gApp->colHkOk = false;
        }
        if (needMouseHook && !gApp->hkMouseHook) {
            if (!cap.empty() && cap.hasMouse()) gApp->capHkOk = false;
            if (!can.empty() && can.hasMouse()) gApp->canHkOk = false;
            if (!rec.empty() && rec.hasMouse()) gApp->recHkOk = false;
            if (!pinClip.empty() && pinClip.hasMouse()) gApp->pinClipHkOk = false;
            if (!col.empty() && col.hasMouse()) gApp->colHkOk = false;
        }
    }

    std::wstring capStr = yg::formatHotkey(gApp->settings.hkCapture);
    std::wstring canStr = yg::formatHotkey(gApp->settings.hkCanvas);
    std::wstring recStr = yg::formatHotkey(gApp->settings.hkRecord);
    gApp->tray.updateTip(capStr, canStr, recStr);

    if (notifyConflict) {
        if (!gApp->capHkOk) {
            wchar_t buf[256]{};
            swprintf_s(buf, yg::tr(yg::StrId::HotkeyBusyCapture), capStr.c_str());
            gApp->tray.showBalloon(yg::tr(yg::StrId::AppName), buf);
        } else if (!gApp->canHkOk) {
            wchar_t buf[256]{};
            swprintf_s(buf, yg::tr(yg::StrId::HotkeyBusyCanvas), canStr.c_str());
            gApp->tray.showBalloon(yg::tr(yg::StrId::AppName), buf);
        } else if (!gApp->recHkOk) {
            wchar_t buf[256]{};
            swprintf_s(buf, yg::tr(yg::StrId::HotkeyBusyRecord), recStr.c_str());
            gApp->tray.showBalloon(yg::tr(yg::StrId::AppName), buf);
        }
    }
}

bool isAppCompletelyIdle() {
    if (!gApp) return false;
    return !gApp->overlay.isOpen()
        && !gApp->scroll.isActive()
        && !gApp->presenter.isActive()
        && !gApp->recorder.isOpen()
        && !gApp->videoEditor.isOpen()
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
    scb.onApplySettings = [](const yg::AppSettings& s, bool& outCapOk, bool& outCanOk, bool& outRecOk,
                             bool& outPinClipOk, bool& outColOk) {
        if (!gApp) return;
        gApp->settings = s;
        yg::setActiveAppSettings(s);
        yg::langInitFromCode(s.langCode);
        registerGlobalHotkeys(false);
        gApp->presenter.setPassHotkey(s.hkCanvasPass);
        outCapOk = gApp->capHkOk;
        outCanOk = gApp->canHkOk;
        outRecOk = gApp->recHkOk;
        outPinClipOk = gApp->pinClipHkOk;
        outColOk = gApp->colHkOk;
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
                           gApp->settings, gApp->capHkOk, gApp->canHkOk, gApp->recHkOk,
                           gApp->pinClipHkOk, gApp->colHkOk, std::move(scb));
}

void startRecordSession(bool toggleIfOpen) {
    if (!gApp) return;
    if (gApp->recorder.isOpen()) {
        if (toggleIfOpen) gApp->recorder.toggleStartStop();
        return;
    }
    if (gApp->scroll.isActive()) gApp->scroll.cancel();
    cancelIdleReclaim();

    yg::RecorderSessionCallbacks rcb;
    rcb.onSettingsChanged = [](const yg::AppSettings& s) {
        if (!gApp) return;
        gApp->settings = s;
        yg::setActiveAppSettings(s);
    };
    rcb.onNotify = [](const wchar_t* t, const wchar_t* b) {
        if (gApp) gApp->tray.showBalloon(t, b);
    };
    rcb.onFinished = [](yg::RecordedSessionResult res) {
        if (!gApp || !res.ok) return;
        cancelIdleReclaim();
        const std::wstring rawPath = res.tempMp4Path;
        yg::VideoEditorCallbacks ecb;
        ecb.onNotify = [](const wchar_t* t, const wchar_t* b) {
            if (gApp) gApp->tray.showBalloon(t, b);
        };
        ecb.onClosed = []() {
            yg::trimWorkingSet();
            scheduleIdleReclaim();
        };
        if (!gApp->videoEditor.open(gApp->hInst, gApp->hostHwnd, std::move(res), gApp->settings, std::move(ecb))) {
            // 剪辑窗口打开失败时绝不静默丢失录像：自动抢救保留到 Recordings 目录并明确提示用户
            std::wstring savedPath = rawPath;
            if (!rawPath.empty() && GetFileAttributesW(rawPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                std::wstring dir = gApp->settings.recSaveDir.empty() ? yg::getDefaultRecordSaveDir() : gApp->settings.recSaveDir;
                SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
                SYSTEMTIME st{};
                GetLocalTime(&st);
                wchar_t name[96]{};
                swprintf_s(name, L"YGShot_recovered_%04u%02u%02u_%02u%02u%02u.mp4",
                           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
                if (!dir.empty() && dir.back() != L'\\' && dir.back() != L'/') dir += L'\\';
                std::wstring target = dir + name;
                if (MoveFileExW(rawPath.c_str(), target.c_str(), MOVEFILE_COPY_ALLOWED | MOVEFILE_REPLACE_EXISTING) ||
                    CopyFileW(rawPath.c_str(), target.c_str(), FALSE)) {
                    savedPath = target;
                }
            }
            wchar_t msg[1280]{};
            swprintf_s(msg, yg::tr(yg::StrId::EditorOpenFailRecoveredFmt), savedPath.c_str());
            MessageBoxW(nullptr, msg, yg::kAppName, MB_OK | MB_ICONWARNING | MB_TOPMOST);
            yg::trimWorkingSet();
            scheduleIdleReclaim();
        }
    };
    rcb.onClosed = []() {
        yg::trimWorkingSet();
        scheduleIdleReclaim();
    };
    gApp->recorder.open(gApp->hInst, gApp->hostHwnd, gApp->settings, std::move(rcb));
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

// 托盘「录屏文件夹」：直接进入录像保存目录（与录屏设置弹窗里的「打开文件夹」行为一致）
void openRecordSaveDir() {
    if (!gApp) return;
    std::wstring dir = gApp->settings.recSaveDir.empty() ? yg::getDefaultRecordSaveDir() : gApp->settings.recSaveDir;
    if (dir.empty()) return;
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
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

constexpr DWORD kCopyDataOpenProject = 0x5947504A; // "YGPJ"

std::wstring projectPathFromArgs(const std::wstring& args) {
    const std::wstring flag = L"--open-project=";
    size_t pos = args.find(flag);
    if (pos == std::wstring::npos) return {};
    pos += flag.size();
    if (pos >= args.size()) return {};
    if (args[pos] == L'"') {
        const size_t end = args.find(L'"', pos + 1);
        return (end == std::wstring::npos) ? args.substr(pos + 1) : args.substr(pos + 1, end - pos - 1);
    }
    const size_t end = args.find_first_of(L" \t", pos);
    return (end == std::wstring::npos) ? args.substr(pos) : args.substr(pos, end - pos);
}

void openProjectFromPath(const std::wstring& path) {
    if (!gApp) return;
    yg::VideoEditorCallbacks ecb;
    ecb.onNotify = [](const wchar_t* t, const wchar_t* b) {
        if (gApp) gApp->tray.showBalloon(t, b);
    };
    ecb.onClosed = []() {
        yg::trimWorkingSet();
        scheduleIdleReclaim();
    };
    if (!gApp->videoEditor.openProject(path, gApp->hInst, gApp->hostHwnd, gApp->settings, std::move(ecb))) {
        MessageBoxW(nullptr, yg::tr(yg::StrId::EditorProjectOpenFail), yg::kAppName,
                    MB_OK | MB_ICONINFORMATION);
    }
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
        } else if (wp == yg::HOTKEY_RECORD) {
            startRecordSession(true);
        }
        return 0;

    case yg::WM_OPEN_PROJECT: {
        auto* p = reinterpret_cast<std::wstring*>(lp);
        if (p) {
            openProjectFromPath(*p);
            delete p;
        }
        return 0;
    }

    case WM_COPYDATA: {
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
        if (cds && cds->dwData == kCopyDataOpenProject && cds->lpData && cds->cbData >= sizeof(wchar_t)) {
            std::wstring path(static_cast<const wchar_t*>(cds->lpData), cds->cbData / sizeof(wchar_t));
            while (!path.empty() && path.back() == L'\0') path.pop_back();
            if (!path.empty()) openProjectFromPath(path);
        }
        return TRUE;
    }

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
                                       yg::formatHotkey(gApp->settings.hkCanvas),
                                       yg::formatHotkey(gApp->settings.hkRecord),
                                       yg::formatHotkey(gApp->settings.hkPinClipboard),
                                       yg::formatHotkey(gApp->settings.hkCollection));
        }
        return 0;

    case WM_COMMAND:
        if (!gApp) return 0;
        switch (LOWORD(wp)) {
        case yg::IDM_TRAY_CAPTURE:        startCaptureSession(); break;
        case yg::IDM_TRAY_PRESENTER:      togglePresenterSession(); break;
        case yg::IDM_TRAY_RECORD:         startRecordSession(false); break;
        case yg::IDM_TRAY_PIN_CLIPBOARD:  pinFromClipboard(); break;
        case yg::IDM_TRAY_HISTORY:        openHistoryPanel(); break;
        case yg::IDM_TRAY_TOGGLE_PINS:    gApp->pins.toggleAllVisible(); break;
        case yg::IDM_TRAY_UNTHROUGH_PINS: gApp->pins.disableAllClickThrough(); break;
        case yg::IDM_TRAY_CLOSE_ALL_PINS: gApp->pins.closeAll(); break;
        case yg::IDM_TRAY_RECORD_DIR:     openRecordSaveDir(); break;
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
    // 导出运行期降级自测开关：指定全局帧注入一次硬失败，验证真续写链路（产品路径不带此参数）
    const std::wstring kInjectFlag = L"--export-fail-frame=";
    const size_t injectPos = args.find(kInjectFlag);
    if (injectPos != std::wstring::npos) {
        yg::setExportInjectFailFrame(_wtoi(args.c_str() + injectPos + kInjectFlag.size()));
    }
    if (args.find(L"--export-pixel-test") != std::wstring::npos) {
        return yg::runExportPixelTestCli();
    }
    if (args.find(L"--nv12-convert-test") != std::wstring::npos) {
        return yg::runNv12ConvertSelfTest();
    }
    if (args.find(L"--decode-profile-test=") != std::wstring::npos) {
        return yg::runDecodeProfileCli(args);
    }
    if (args.find(L"--decode-color-compare=") != std::wstring::npos) {
        return yg::runDecodeColorCompareCli(args);
    }
    if (args.find(L"--clip-diff=") != std::wstring::npos) {
        return yg::runClipDiffCli(args);
    }
    if (args.find(L"--gpu-pipe-probe=") != std::wstring::npos) {
        return yg::runGpuPipeProbeCli(args);
    }
    if (args.find(L"--segment-writer-test") != std::wstring::npos) {
        return yg::runSegmentWriterTestCli();
    }
    if (args.find(L"--concat-compat-test=") != std::wstring::npos) {
        return yg::runConcatCompatTestCli(args);
    }
    if (args.find(L"--export-project-test") != std::wstring::npos) {
        return yg::runExportProjectTestCli();
    }
    if (args.find(L"--export-project=") != std::wstring::npos) {
        return yg::runExportProjectCli(args);
    }
    if (args.find(L"--cursor-telemetry-test") != std::wstring::npos) {
        return yg::ScreenRecorder::runCursorTelemetryTest();
    }
    if (args.find(L"--cursor-composite-test") != std::wstring::npos) {
        return yg::ScreenRecorder::runCursorCompositeTest();
    }
    if (args.find(L"--cursor-dirty-test") != std::wstring::npos) {
        return yg::ScreenRecorder::runCursorDirtyTest();
    }
    if (args.find(L"--record-test") != std::wstring::npos) {
        return yg::runRecordSelfTestCli();
    }
    if (args.find(L"--bench-capture") != std::wstring::npos) {
        return runCaptureBenchCli();
    }
#if defined(YGSHOT_ENABLE_BENCH)
    if (args.find(L"--rec-bench=") != std::wstring::npos) {
        return yg::runRecBenchCli(args);
    }
#endif

    // 单实例检查：重复启动直接唤起已有实例开始截图
    // 注意：CreateMutexW 成功新建互斥体时不清空 GetLastError，若启动阶段残留过
    // ERROR_ALREADY_EXISTS 会把自己误判成"已有实例"。先显式清零再判断。
    SetLastError(ERROR_SUCCESS);
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, yg::kMutexName);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(kHostClass, nullptr)) {
            const std::wstring openPath = projectPathFromArgs(args);
            if (!openPath.empty()) {
                COPYDATASTRUCT cds{};
                cds.dwData = kCopyDataOpenProject;
                cds.cbData = static_cast<DWORD>((openPath.size() + 1) * sizeof(wchar_t));
                cds.lpData = const_cast<wchar_t*>(openPath.c_str());
                SendMessageTimeoutW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                                    SMTO_ABORTIFHUNG, 5000, nullptr);
            } else if (args.find(L"--enter=pin") != std::wstring::npos) {
                PostMessageW(existing, yg::WM_PIN_CLIPBOARD, 0, 0);
            } else {
                PostMessageW(existing, yg::WM_START_CAPTURE, 0, 0);
            }
        }
        CloseHandle(hMutex);
        return 0;
    }

    // 仅主 GUI 进程安装崩溃诊断（CLI / worker 子进程不写日志，避免污染 exe 目录）
    SetUnhandledExceptionFilter(crashDiagnosticFilter);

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

    const std::wstring openProjectPath = projectPathFromArgs(args);
    if (!openProjectPath.empty()) {
        PostMessageW(app.hostHwnd, yg::WM_OPEN_PROJECT, 0,
                     reinterpret_cast<LPARAM>(new std::wstring(openProjectPath)));
    } else if (args.find(L"--enter=pin") != std::wstring::npos) {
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
    app.recorder.close(true);
    app.videoEditor.close();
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
