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

void InitDpiAwareness();

// Query effective DPI (96 = 100%, 144 = 150%, 192 = 200%, ...).
UINT GetDpiForHwnd(HWND hWnd);
UINT GetDpiForScreenPoint(POINT ptScreen);
UINT GetDpiForScreenRect(const RECT& rcScreen);
RECT GetMonitorRectForScreenPoint(POINT ptScreen);
RECT GetMonitorRectForScreenRect(const RECT& rcScreen);

inline int DpiScale(int value, UINT dpi) {
    return MulDiv(value, static_cast<int>(dpi), 96);
}

inline float DpiScaleF(float value, UINT dpi) {
    return value * (static_cast<float>(dpi) / 96.0f);
}

} // namespace snap
