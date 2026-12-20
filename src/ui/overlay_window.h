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

bool IsOverlayActive();
HWND GetOverlayHwnd();
void StartOverlayCapture();
void CloseOverlayIfActive();

} // namespace snap
