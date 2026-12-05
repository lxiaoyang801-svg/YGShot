#pragma once

#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlwapi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace yg {

constexpr wchar_t kAppName[] = L"YGShot";
constexpr wchar_t kMutexName[] = L"Local\\YGShot_SingleInstance_Mutex_v1";
constexpr int IDI_APP_ICON = 101;

inline HICON loadAppIconShared(HINSTANCE hInst, bool smallIcon) {
    int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
    int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
    HICON h = static_cast<HICON>(LoadImageW(
        hInst ? hInst : GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, cx, cy, LR_SHARED | LR_DEFAULTCOLOR));
    return h ? h : LoadIconW(nullptr, IDI_APPLICATION);
}

// 自定义窗口消息
enum : UINT {
    WM_TRAY_ICON       = WM_APP + 100,
    WM_START_CAPTURE   = WM_APP + 101,
    WM_PIN_CLIPBOARD   = WM_APP + 102,
    WM_CAPTURE_CLOSED  = WM_APP + 103,
    WM_HISTORY_REFRESH = WM_APP + 104,
    WM_ASYNC_NOTIFY    = WM_APP + 105,
};

// 全局热键 ID
enum : int {
    HOTKEY_CAPTURE       = 1, // Ctrl+1
    HOTKEY_PIN_CLIPBOARD = 2,
    HOTKEY_TOGGLE_PINS   = 3,
    HOTKEY_HISTORY       = 4,
    HOTKEY_PRESENTER     = 5, // Ctrl+2
};

// 32bpp BGRA 像素图像（自顶向下，stride = width * 4）
struct ImageBuffer {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels; // BGRA 顺序

    bool empty() const { return width <= 0 || height <= 0 || pixels.empty(); }
    int stride() const { return width * 4; }

    void reset() {
        width = 0;
        height = 0;
        pixels.clear();
        pixels.shrink_to_fit();
    }

    uint32_t pixelAt(int x, int y) const {
        if (x < 0 || y < 0 || x >= width || y >= height) return 0;
        const uint8_t* p = pixels.data() + (static_cast<size_t>(y) * width + x) * 4;
        return static_cast<uint32_t>(p[0]) |
               (static_cast<uint32_t>(p[1]) << 8) |
               (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    }
};

// 全局按需 D2D/DWrite/WIC 工厂（静态生命周期，体积极小）
struct GraphicsFactories {
    ComPtr<ID2D1Factory> d2d;
    ComPtr<IDWriteFactory> dwrite;
    ComPtr<IWICImagingFactory> wic;

    bool init() {
        if (d2d && dwrite && wic) return true;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d.ReleaseAndGetAddressOf())))
            return false;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwrite.ReleaseAndGetAddressOf()))))
            return false;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(wic.ReleaseAndGetAddressOf()))))
            return false;
        return true;
    }

    void release() {
        wic.Reset();
        dwrite.Reset();
        d2d.Reset();
    }
};

inline GraphicsFactories& gfx() {
    static GraphicsFactories inst;
    return inst;
}

inline D2D1_COLOR_F colorFromRGB(uint32_t rgb, float a = 1.0f) {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f,
        a);
}

inline RECT normalizeRect(int x1, int y1, int x2, int y2) {
    return RECT{ std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2) };
}

inline int rectW(const RECT& r) { return std::max<int>(0, r.right - r.left); }
inline int rectH(const RECT& r) { return std::max<int>(0, r.bottom - r.top); }

inline float getSystemFallbackDpiScale() {
    HDC hdc = GetDC(nullptr);
    int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
    if (hdc) ReleaseDC(nullptr, hdc);
    return dpi > 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

inline float getDpiScaleForPoint(POINT pt) {
    using FnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static FnGetDpiForMonitor pGetDpiForMonitor = []() -> FnGetDpiForMonitor {
        if (HMODULE mod = LoadLibraryW(L"shcore.dll")) {
            return reinterpret_cast<FnGetDpiForMonitor>(GetProcAddress(mod, "GetDpiForMonitor"));
        }
        return nullptr;
    }();

    if (pGetDpiForMonitor) {
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        UINT dx = 96, dy = 96;
        if (mon && SUCCEEDED(pGetDpiForMonitor(mon, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy)) && dx > 0) {
            return static_cast<float>(dx) / 96.0f;
        }
    }
    return getSystemFallbackDpiScale();
}

inline float getDpiScaleForWindow(HWND hwnd) {
    using FnGetDpiForWindow = UINT(WINAPI*)(HWND);
    static FnGetDpiForWindow pGetDpiForWindow = []() -> FnGetDpiForWindow {
        if (HMODULE mod = GetModuleHandleW(L"user32.dll")) {
            return reinterpret_cast<FnGetDpiForWindow>(GetProcAddress(mod, "GetDpiForWindow"));
        }
        return nullptr;
    }();

    if (hwnd && pGetDpiForWindow) {
        UINT dpi = pGetDpiForWindow(hwnd);
        if (dpi > 0) return static_cast<float>(dpi) / 96.0f;
    }
    if (hwnd) {
        RECT rc{};
        if (GetWindowRect(hwnd, &rc)) {
            return getDpiScaleForPoint(POINT{ (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 });
        }
    }
    return getSystemFallbackDpiScale();
}

// 收缩进程工作集，空闲待机时尽量归还物理内存
inline void trimWorkingSet() {
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

} // namespace yg
