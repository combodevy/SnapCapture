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

namespace snap {

HICON CreateTrayCameraIcon(int sizePx = 0);
bool AddTrayIcon(HWND hWndMain);
void RemoveTrayIcon(HWND hWndMain);
void ShowTrayContextMenu(HWND hWndMain);

} // namespace snap
