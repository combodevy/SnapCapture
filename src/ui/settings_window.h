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

void OpenSettingsWindow();
void CloseSettingsWindow();
HWND GetSettingsWindowHwnd();

} // namespace snap
