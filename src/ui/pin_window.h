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

// Create an independent always-on-top pinned image window from `hBmp`.
// Takes ownership of `hBmp` if `takeOwnership` is true; otherwise clones it.
bool CreatePinWindow(HBITMAP hBmp, POINT screenTopLeft, bool takeOwnership = true);

void CloseAllPinWindows();
size_t GetPinWindowCount();

} // namespace snap
