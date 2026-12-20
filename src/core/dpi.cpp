#include "core/dpi.h"

#include <cstring>

#ifndef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((HANDLE)-4)
#endif

namespace snap {

namespace {

template <typename FnPtr>
FnPtr LoadProc(HMODULE mod, const char* name) {
    if (!mod) return nullptr;
    FARPROC raw = GetProcAddress(mod, name);
    FnPtr fn = nullptr;
    std::memcpy(&fn, &raw, sizeof(fn));
    return fn;
}

UINT GetDpiForMonitorHandle(HMONITOR hMon) {
    if (!hMon) return 96;
    static HMODULE s_shcore = LoadLibraryW(L"shcore.dll");
    using PfnGetDpiForMonitor = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static auto s_fn = LoadProc<PfnGetDpiForMonitor>(s_shcore, "GetDpiForMonitor");
    if (s_fn) {
        UINT dpiX = 96, dpiY = 96;
        if (SUCCEEDED(s_fn(hMon, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX >= 72) {
            return dpiX;
        }
    }
    HDC hdc = GetDC(nullptr);
    UINT dpi = 96;
    if (hdc) {
        int val = GetDeviceCaps(hdc, LOGPIXELSX);
        if (val >= 72) dpi = static_cast<UINT>(val);
        ReleaseDC(nullptr, hdc);
    }
    return dpi;
}

} // namespace

void InitDpiAwareness() {
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        using PfnSetCtx = BOOL(WINAPI*)(HANDLE);
        auto fn = LoadProc<PfnSetCtx>(hUser32, "SetProcessDpiAwarenessContext");
        if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            return;
        }
    }

    HMODULE hShcore = LoadLibraryW(L"shcore.dll");
    if (hShcore) {
        using PfnSetAwareness = HRESULT(WINAPI*)(int);
        auto fn = LoadProc<PfnSetAwareness>(hShcore, "SetProcessDpiAwareness");
        if (fn && SUCCEEDED(fn(2 /* PROCESS_PER_MONITOR_DPI_AWARE */))) {
            FreeLibrary(hShcore);
            return;
        }
        FreeLibrary(hShcore);
    }

    if (hUser32) {
        using PfnSetAware = BOOL(WINAPI*)();
        auto fn = LoadProc<PfnSetAware>(hUser32, "SetProcessDPIAware");
        if (fn) fn();
    }
}

UINT GetDpiForHwnd(HWND hWnd) {
    if (hWnd) {
        HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
        using PfnGetDpiForWindow = UINT(WINAPI*)(HWND);
        static auto s_fn = LoadProc<PfnGetDpiForWindow>(hUser32, "GetDpiForWindow");
        if (s_fn) {
            UINT dpi = s_fn(hWnd);
            if (dpi >= 72) return dpi;
        }
        HMONITOR hMon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
        if (hMon) return GetDpiForMonitorHandle(hMon);
    }
    return GetDpiForMonitorHandle(MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));
}

UINT GetDpiForScreenPoint(POINT ptScreen) {
    HMONITOR hMon = MonitorFromPoint(ptScreen, MONITOR_DEFAULTTONEAREST);
    return GetDpiForMonitorHandle(hMon);
}

UINT GetDpiForScreenRect(const RECT& rcScreen) {
    HMONITOR hMon = MonitorFromRect(&rcScreen, MONITOR_DEFAULTTONEAREST);
    return GetDpiForMonitorHandle(hMon);
}

RECT GetMonitorRectForScreenPoint(POINT ptScreen) {
    HMONITOR hMon = MonitorFromPoint(ptScreen, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        return mi.rcMonitor;
    }
    return RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
}

RECT GetMonitorRectForScreenRect(const RECT& rcScreen) {
    HMONITOR hMon = MonitorFromRect(&rcScreen, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        return mi.rcMonitor;
    }
    return RECT{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
}

} // namespace snap
