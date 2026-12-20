#pragma once

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <gdiplus.h>

// Custom application messages
constexpr UINT WM_TRAY_MSG         = WM_USER + 100;
constexpr UINT WM_TRIGGER_CAPTURE  = WM_USER + 101;
constexpr UINT WM_HOTKEY_RECORDED  = WM_USER + 102;
constexpr UINT WM_OPEN_SETTINGS    = WM_USER + 103;

// Tray icon & menu IDs
constexpr UINT TRAY_ICON_ID        = 1;
constexpr UINT ID_TRAY_CAPTURE     = 2001;
constexpr UINT ID_TRAY_SETTINGS    = 2002;
constexpr UINT ID_TRAY_AUTOSTART   = 2003;
constexpr UINT ID_TRAY_QUIT        = 2004;
constexpr UINT ID_TRAY_RELOADHOOKS = 2005;
constexpr UINT ID_TRAY_CLOSEPINS   = 2006;

// Window class names
constexpr const wchar_t* kMainWindowClass     = L"CaptureToolMainClass";
constexpr const wchar_t* kOverlayWindowClass  = L"CaptureToolOverlayClass";
constexpr const wchar_t* kSettingsWindowClass = L"CaptureToolSettingsClass";
constexpr const wchar_t* kLongPanelClass      = L"CaptureToolLongPanelClass";
constexpr const wchar_t* kLongFrameClass      = L"CaptureToolLongFrameClass";
constexpr const wchar_t* kPinWindowClass      = L"CaptureToolPinWindowClass";

#ifndef WDA_NONE
#define WDA_NONE 0x00000000
#endif
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

namespace snap {

struct AppGlobals {
    HINSTANCE hInstance = nullptr;
    HWND hWndMain = nullptr;
    ULONG_PTR gdiplusToken = 0;
    UINT msgTaskbarCreated = 0;
};

extern AppGlobals g_app;

void TriggerCapture();
void OpenSettingsWindow();
void ShowTrayNotification(const wchar_t* title, const wchar_t* message, DWORD infoFlags = NIIF_INFO);

} // namespace snap
