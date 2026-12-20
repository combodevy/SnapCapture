#include "system/tray.h"
#include "annotation/renderer.h"
#include "app.h"
#include "core/config.h"
#include "ui/pin_window.h"

#include <gdiplus.h>
#include <shellapi.h>

#include <algorithm>
#include <string>

namespace snap {

HICON CreateTrayCameraIcon(int sizePx) {
    int size = sizePx > 0 ? sizePx : std::max(32, GetSystemMetrics(SM_CXICON));
    using namespace Gdiplus;

    Bitmap bmp(size, size, PixelFormat32bppARGB);
    if (bmp.GetLastStatus() != Ok) return nullptr;

    {
        Graphics g(&bmp);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.Clear(Color(0, 0, 0, 0));

        REAL s = static_cast<REAL>(size) / 32.0f;

        // Viewfinder top hump
        SolidBrush brandBlue(Color(255, 0, 174, 255));
        FillRoundedRectangle(g, &brandBlue, 10.0f * s, 4.0f * s, 12.0f * s, 7.0f * s, 2.5f * s);

        // Camera body
        FillRoundedRectangle(g, &brandBlue, 2.0f * s, 8.0f * s, 28.0f * s, 20.0f * s, 4.5f * s);

        // Subtle inner highlight border
        Pen rimPen(Color(90, 255, 255, 255), std::max(1.0f, 1.0f * s));
        DrawRoundedRectangle(g, &rimPen, 2.5f * s, 8.5f * s, 27.0f * s, 19.0f * s, 4.2f * s);

        // Outer lens ring (white)
        SolidBrush whiteBrush(Color(255, 255, 255, 255));
        g.FillEllipse(&whiteBrush, 9.0f * s, 11.0f * s, 14.0f * s, 14.0f * s);

        // Inner lens (deep blue)
        SolidBrush darkBlue(Color(255, 0, 108, 185));
        g.FillEllipse(&darkBlue, 11.8f * s, 13.8f * s, 8.4f * s, 8.4f * s);

        // Lens highlight glint
        g.FillEllipse(&whiteBrush, 13.2f * s, 15.0f * s, 2.8f * s, 2.8f * s);

        // Flash dot
        SolidBrush flashYellow(Color(255, 255, 224, 102));
        g.FillEllipse(&flashYellow, 23.8f * s, 10.8f * s, 3.2f * s, 3.2f * s);
    }

    HICON hIcon = nullptr;
    bmp.GetHICON(&hIcon);
    return hIcon;
}

bool AddTrayIcon(HWND hWndMain) {
    if (!hWndMain) return false;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hWndMain;
    nid.uID = TRAY_ICON_ID;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY_MSG;
    nid.hIcon = CreateTrayCameraIcon();
    wcscpy_s(nid.szTip, L"SnapCapture - 轻量原生截图工具");
    BOOL ok = Shell_NotifyIconW(NIM_ADD, &nid);
    if (nid.hIcon) DestroyIcon(nid.hIcon);
    return ok != FALSE;
}

void RemoveTrayIcon(HWND hWndMain) {
    if (!hWndMain) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hWndMain;
    nid.uID = TRAY_ICON_ID;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

void ShowTrayNotification(const wchar_t* title, const wchar_t* message, DWORD infoFlags) {
    if (!g_app.hWndMain) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = g_app.hWndMain;
    nid.uID = TRAY_ICON_ID;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = infoFlags;
    wcsncpy_s(nid.szInfoTitle, title ? title : L"SnapCapture", _TRUNCATE);
    wcsncpy_s(nid.szInfo, message ? message : L"", _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void ShowTrayContextMenu(HWND hWndMain) {
    POINT pt{};
    GetCursorPos(&pt);

    HMENU hMenu = CreatePopupMenu();
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_CAPTURE, L"开始截图");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_SETTINGS, L"设置中心");
    AppendMenuW(hMenu, MF_STRING | (g_config.auto_start ? MF_CHECKED : MF_UNCHECKED),
                ID_TRAY_AUTOSTART, L"开机自启动");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_RELOADHOOKS, L"重新装载快捷键钩子");

    size_t pinCount = GetPinWindowCount();
    if (pinCount > 0) {
        std::wstring closePinsText = L"关闭全部贴图 (" + std::to_wstring(pinCount) + L")";
        AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(hMenu, MF_STRING, ID_TRAY_CLOSEPINS, closePinsText.c_str());
    }

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_QUIT, L"退出工具");

    SetForegroundWindow(hWndMain);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hWndMain, nullptr);
    PostMessageW(hWndMain, WM_NULL, 0, 0);
    DestroyMenu(hMenu);
}

} // namespace snap
