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

#include <string>

namespace snap {

int GetEncoderClsid(const WCHAR* mimeType, CLSID* pClsid);
std::wstring BuildTimestampedScreenshotName();
std::wstring JoinPath(const std::wstring& dir, const std::wstring& name);

bool CopyBitmapToClipboard(HBITMAP hBmp);
bool CopyTextToClipboard(const std::wstring& text);
bool SaveBitmapToFile(HBITMAP hBmp, const std::wstring& filepath);
bool SaveBitmapToConfiguredDirectory(HBITMAP hBmp, std::wstring& outPath);
bool SaveBitmapWithDialog(HWND hWnd, HBITMAP hBmp, std::wstring& outPath);
bool FinalizeCaptureOutput(HWND hWnd, HBITMAP hBmp, bool showSaveDialog, std::wstring* outSavedPath = nullptr);

} // namespace snap
