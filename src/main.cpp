#include "app.h"
#include "core/config.h"
#include "core/dpi.h"
#include "core/font_cache.h"
#include "system/hotkey.h"
#include "system/tray.h"
#include "ui/overlay_window.h"
#include "ui/pin_window.h"
#include "ui/settings_window.h"

#include <gdiplus.h>

namespace snap {

AppGlobals g_app{};

void TriggerCapture() {
    StartOverlayCapture();
}

namespace {

constexpr UINT_PTR kTimerHookWatchdog = 2;

LRESULT CALLBACK MainWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_app.msgTaskbarCreated != 0 && msg == g_app.msgTaskbarCreated) {
        // Explorer restarted -> re-register tray icon automatically
        AddTrayIcon(hWnd);
        return 0;
    }

    switch (msg) {
        case WM_TRIGGER_CAPTURE:
            TriggerCapture();
            return 0;
        case WM_OPEN_SETTINGS:
            OpenSettingsWindow();
            return 0;
        case WM_TIMER:
            if (wParam == kTimerHookWatchdog) {
                if (!IsOverlayActive() && !HotkeyManager::Instance().AreHooksInstalled()) {
                    HotkeyManager::Instance().StartHooks();
                }
            }
            return 0;
        case WM_TRAY_MSG:
            if (lParam == WM_RBUTTONUP) {
                ShowTrayContextMenu(hWnd);
            } else if (lParam == WM_LBUTTONDBLCLK) {
                TriggerCapture();
            }
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
                case ID_TRAY_CAPTURE:
                    TriggerCapture();
                    break;
                case ID_TRAY_SETTINGS:
                    OpenSettingsWindow();
                    break;
                case ID_TRAY_AUTOSTART:
                    g_config.auto_start = !g_config.auto_start;
                    SaveConfig();
                    ApplyAutostart();
                    break;
                case ID_TRAY_RELOADHOOKS:
                    HotkeyManager::Instance().StopHooks();
                    HotkeyManager::Instance().UpdateFromConfig(g_config.hotkey);
                    HotkeyManager::Instance().StartHooks();
                    if (HotkeyManager::Instance().AreHooksInstalled()) {
                        ShowTrayNotification(L"SnapCapture", L"快捷键钩子已重新装载。", NIIF_INFO);
                    } else {
                        ShowTrayNotification(L"SnapCapture", L"钩子装载失败，请尝试重启程序。", NIIF_WARNING);
                    }
                    break;
                case ID_TRAY_CLOSEPINS:
                    CloseAllPinWindows();
                    break;
                case ID_TRAY_QUIT:
                    DestroyWindow(hWnd);
                    break;
                default:
                    break;
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hWnd, kTimerHookWatchdog);
            // Cleanly tear down every child/popup window BEFORE GdiplusShutdown()
            CloseOverlayIfActive();
            CloseSettingsWindow();
            CloseAllPinWindows();
            RemoveTrayIcon(hWnd);
            HotkeyManager::Instance().StopHooks();
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

} // namespace
} // namespace snap

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int) {
    using namespace snap;
    g_app.hInstance = hInstance;

    InitDpiAwareness();

    // Single instance: launching a second copy triggers capture directly on the running instance!
    SetLastError(ERROR_SUCCESS);
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"CaptureTool_Mutex_Lock_v2");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kMainWindowClass, nullptr);
        if (existing) {
            PostMessageW(existing, WM_TRIGGER_CAPTURE, 0, 0);
        } else {
            MessageBoxW(nullptr, L"SnapCapture 已在运行中，请检查系统托盘区域。",
                        L"SnapCapture", MB_OK | MB_ICONINFORMATION);
        }
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    LoadConfig();
    ApplyAutostart();

    Gdiplus::GdiplusStartupInput gdipInput;
    if (Gdiplus::GdiplusStartup(&g_app.gdiplusToken, &gdipInput, nullptr) != Gdiplus::Ok) {
        if (hMutex) CloseHandle(hMutex);
        return 1;
    }

    g_app.msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MainWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kMainWindowClass;
    RegisterClassExW(&wc);

    g_app.hWndMain = CreateWindowExW(
        0, kMainWindowClass, L"CaptureToolMain",
        0, 0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);

    if (!g_app.hWndMain) {
        FontCache::Instance().Clear();
        Gdiplus::GdiplusShutdown(g_app.gdiplusToken);
        if (hMutex) CloseHandle(hMutex);
        return 1;
    }

    AddTrayIcon(g_app.hWndMain);

    HotkeyManager::Instance().UpdateFromConfig(g_config.hotkey);
    HotkeyManager::Instance().StartHooks();
    SetTimer(g_app.hWndMain, kTimerHookWatchdog, 5000, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Strict shutdown order: destroy all GDI+ objects before GdiplusShutdown
    CloseOverlayIfActive();
    CloseSettingsWindow();
    CloseAllPinWindows();
    FontCache::Instance().Clear();
    Gdiplus::GdiplusShutdown(g_app.gdiplusToken);
    if (hMutex) CloseHandle(hMutex);
    return static_cast<int>(msg.wParam);
}
