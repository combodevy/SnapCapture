#include "capture/clipboard_io.h"
#include "app.h"
#include "core/config.h"

#include <commdlg.h>
#include <gdiplus.h>
#include <shlobj.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace snap {

namespace {

bool OpenClipboardWithRetry(HWND owner) {
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (OpenClipboard(owner)) return true;
        Sleep(15);
    }
    return false;
}

// Create an opaque 24bpp Gdiplus::Bitmap copy from an HBITMAP so GDI+ PNG encoding
// never inherits zeroed alpha channels from GDI BitBlt.
std::unique_ptr<Gdiplus::Bitmap> CreateOpaqueGdiplusBitmap(HBITMAP hBmp) {
    if (!hBmp) return nullptr;
    BITMAP bm{};
    if (GetObjectW(hBmp, sizeof(BITMAP), &bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight <= 0) {
        return nullptr;
    }

    int w = bm.bmWidth;
    int h = bm.bmHeight;
    std::unique_ptr<Gdiplus::Bitmap> out(new Gdiplus::Bitmap(w, h, PixelFormat24bppRGB));
    if (!out || out->GetLastStatus() != Gdiplus::Ok) return nullptr;

    Gdiplus::Rect rc(0, 0, w, h);
    Gdiplus::BitmapData bd{};
    if (out->LockBits(&rc, Gdiplus::ImageLockModeWrite, PixelFormat24bppRGB, &bd) != Gdiplus::Ok) {
        return nullptr;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h; // top-down matches GDI+ Scan0
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 24;
    bmi.bmiHeader.biCompression = BI_RGB;

    int dibStride = ((w * 24 + 31) / 32) * 4;
    HDC hDC = GetDC(nullptr);
    if (bd.Stride == dibStride) {
        GetDIBits(hDC, hBmp, 0, static_cast<UINT>(h), bd.Scan0, &bmi, DIB_RGB_COLORS);
    } else {
        try {
            std::vector<uint8_t> tmp(static_cast<size_t>(dibStride) * static_cast<size_t>(h));
            if (GetDIBits(hDC, hBmp, 0, static_cast<UINT>(h), tmp.data(), &bmi, DIB_RGB_COLORS)) {
                int copyBytes = w * 3;
                for (int y = 0; y < h; ++y) {
                    std::memcpy(static_cast<uint8_t*>(bd.Scan0) + static_cast<size_t>(y) * static_cast<size_t>(bd.Stride),
                                tmp.data() + static_cast<size_t>(y) * static_cast<size_t>(dibStride),
                                static_cast<size_t>(copyBytes));
                }
            }
        } catch (...) {
            ReleaseDC(nullptr, hDC);
            out->UnlockBits(&bd);
            return nullptr;
        }
    }
    ReleaseDC(nullptr, hDC);
    out->UnlockBits(&bd);
    return out;
}

// 24bpp BI_RGB DIB: universally compatible across Paint, Office, browsers, Electron, WeChat, QQ
// without 32bpp alpha=0 transparency bugs.
HGLOBAL BitmapToDib24(HBITMAP hBitmap) {
    BITMAP bmp{};
    if (GetObjectW(hBitmap, sizeof(BITMAP), &bmp) == 0 || bmp.bmWidth <= 0 || bmp.bmHeight <= 0) {
        return nullptr;
    }

    DWORD stride = static_cast<DWORD>(((bmp.bmWidth * 24 + 31) / 32) * 4);
    SIZE_T imageBytes = static_cast<SIZE_T>(stride) * static_cast<SIZE_T>(bmp.bmHeight);

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = bmp.bmWidth;
    bih.biHeight = bmp.bmHeight; // standard bottom-up DIB for clipboard
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = static_cast<DWORD>(imageBytes);

    HGLOBAL hDIB = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + imageBytes);
    if (!hDIB) return nullptr;

    void* mem = GlobalLock(hDIB);
    if (!mem) {
        GlobalFree(hDIB);
        return nullptr;
    }

    std::memcpy(mem, &bih, sizeof(BITMAPINFOHEADER));
    HDC hDC = GetDC(nullptr);
    int lines = GetDIBits(hDC, hBitmap, 0, static_cast<UINT>(bmp.bmHeight),
                          static_cast<uint8_t*>(mem) + sizeof(BITMAPINFOHEADER),
                          reinterpret_cast<BITMAPINFO*>(mem), DIB_RGB_COLORS);
    ReleaseDC(nullptr, hDC);
    GlobalUnlock(hDIB);

    if (lines == 0) {
        GlobalFree(hDIB);
        return nullptr;
    }
    return hDIB;
}

HGLOBAL BitmapToPngGlobal(HBITMAP hBmp) {
    auto gdiBmp = CreateOpaqueGdiplusBitmap(hBmp);
    if (!gdiBmp) return nullptr;

    CLSID clsidPng{};
    if (GetEncoderClsid(L"image/png", &clsidPng) == -1) return nullptr;

    IStream* pStream = nullptr;
    if (CreateStreamOnHGlobal(nullptr, TRUE, &pStream) != S_OK || !pStream) return nullptr;

    if (gdiBmp->Save(pStream, &clsidPng, nullptr) != Gdiplus::Ok) {
        pStream->Release();
        return nullptr;
    }

    // Use exact written stream size from IStream::Stat rather than over-allocated GlobalSize
    STATSTG stat{};
    SIZE_T exactSize = 0;
    if (SUCCEEDED(pStream->Stat(&stat, STATFLAG_NONAME))) {
        exactSize = static_cast<SIZE_T>(stat.cbSize.QuadPart);
    }

    HGLOBAL hSrc = nullptr;
    if (FAILED(GetHGlobalFromStream(pStream, &hSrc)) || !hSrc) {
        pStream->Release();
        return nullptr;
    }
    if (exactSize == 0) exactSize = GlobalSize(hSrc);

    HGLOBAL hCopy = GlobalAlloc(GMEM_MOVEABLE, exactSize);
    if (hCopy) {
        void* dst = GlobalLock(hCopy);
        void* src = GlobalLock(hSrc);
        if (dst && src) {
            std::memcpy(dst, src, exactSize);
        } else {
            if (src) GlobalUnlock(hSrc);
            if (dst) GlobalUnlock(hCopy);
            GlobalFree(hCopy);
            hCopy = nullptr;
            pStream->Release();
            return nullptr;
        }
        GlobalUnlock(hSrc);
        GlobalUnlock(hCopy);
    }
    pStream->Release();
    return hCopy;
}

} // namespace

int GetEncoderClsid(const WCHAR* mimeType, CLSID* pClsid) {
    static bool s_pngCached = false;
    static CLSID s_pngClsid{};
    if (s_pngCached && wcscmp(mimeType, L"image/png") == 0) {
        *pClsid = s_pngClsid;
        return 0;
    }

    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return -1;

    std::vector<uint8_t> buf(size);
    auto* codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
    if (Gdiplus::GetImageEncoders(num, size, codecs) != Gdiplus::Ok) return -1;

    for (UINT j = 0; j < num; ++j) {
        if (wcscmp(codecs[j].MimeType, mimeType) == 0) {
            *pClsid = codecs[j].Clsid;
            if (wcscmp(mimeType, L"image/png") == 0) {
                s_pngClsid = codecs[j].Clsid;
                s_pngCached = true;
            }
            return static_cast<int>(j);
        }
    }
    return -1;
}

std::wstring BuildTimestampedScreenshotName() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t filename[64] = {};
    swprintf_s(filename, L"SnapCapture_%04d%02d%02d_%02d%02d%02d.png",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return filename;
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
    return dir + L"\\" + name;
}

bool CopyBitmapToClipboard(HBITMAP hBmp) {
    if (!hBmp) return false;

    HGLOBAL hPng = BitmapToPngGlobal(hBmp);
    HGLOBAL hDib = BitmapToDib24(hBmp);
    if (!hPng && !hDib) return false;

    UINT cfPng = RegisterClipboardFormatW(L"PNG");
    if (!OpenClipboardWithRetry(g_app.hWndMain)) {
        if (hPng) GlobalFree(hPng);
        if (hDib) GlobalFree(hDib);
        return false;
    }

    EmptyClipboard();
    bool anyOk = false;
    if (hPng) {
        if (SetClipboardData(cfPng, hPng)) {
            anyOk = true;
            hPng = nullptr; // ownership transferred to OS
        } else {
            GlobalFree(hPng);
        }
    }
    if (hDib) {
        if (SetClipboardData(CF_DIB, hDib)) {
            anyOk = true;
            hDib = nullptr;
        } else {
            GlobalFree(hDib);
        }
    }
    CloseClipboard();
    return anyOk;
}

bool CopyTextToClipboard(const std::wstring& text) {
    if (text.empty()) return false;
    SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) return false;

    void* dst = GlobalLock(hMem);
    if (!dst) {
        GlobalFree(hMem);
        return false;
    }
    std::memcpy(dst, text.c_str(), bytes);
    GlobalUnlock(hMem);

    if (!OpenClipboardWithRetry(g_app.hWndMain)) {
        GlobalFree(hMem);
        return false;
    }

    EmptyClipboard();
    bool ok = (SetClipboardData(CF_UNICODETEXT, hMem) != nullptr);
    if (!ok) GlobalFree(hMem);
    CloseClipboard();
    return ok;
}

bool SaveBitmapToFile(HBITMAP hBmp, const std::wstring& filepath) {
    auto gdiBmp = CreateOpaqueGdiplusBitmap(hBmp);
    if (!gdiBmp) return false;
    CLSID clsidPng{};
    if (GetEncoderClsid(L"image/png", &clsidPng) == -1) return false;
    return gdiBmp->Save(filepath.c_str(), &clsidPng, nullptr) == Gdiplus::Ok;
}

bool SaveBitmapToConfiguredDirectory(HBITMAP hBmp, std::wstring& outPath) {
    if (!hBmp || g_config.save_directory.empty()) return false;
    int createResult = SHCreateDirectoryExW(nullptr, g_config.save_directory.c_str(), nullptr);
    if (createResult != ERROR_SUCCESS &&
        createResult != ERROR_ALREADY_EXISTS &&
        createResult != ERROR_FILE_EXISTS) {
        return false;
    }
    outPath = JoinPath(g_config.save_directory, BuildTimestampedScreenshotName());
    return SaveBitmapToFile(hBmp, outPath);
}

bool SaveBitmapWithDialog(HWND hWnd, HBITMAP hBmp, std::wstring& outPath) {
    if (!hBmp) return false;
    OPENFILENAMEW ofn{};
    wchar_t fileSz[MAX_PATH] = {};
    std::wstring defaultName = BuildTimestampedScreenshotName();
    wcsncpy_s(fileSz, MAX_PATH, defaultName.c_str(), _TRUNCATE);

    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hWnd;
    ofn.lpstrFilter = L"PNG Image (*.png)\0*.png\0";
    ofn.lpstrFile = fileSz;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT;
    ofn.lpstrDefExt = L"png";
    ofn.lpstrInitialDir = g_config.save_directory.empty() ? nullptr : g_config.save_directory.c_str();

    if (!GetSaveFileNameW(&ofn)) return false;
    outPath = ofn.lpstrFile;
    return SaveBitmapToFile(hBmp, outPath);
}

bool FinalizeCaptureOutput(HWND hWnd, HBITMAP hBmp, bool showSaveDialog, std::wstring* outSavedPath) {
    if (!hBmp) return false;

    bool shouldCopy = g_config.save_to_clipboard || (!showSaveDialog && g_config.save_directory.empty());
    bool didCopy = false;
    bool didSave = false;
    std::wstring savedPath;

    if (shouldCopy) {
        didCopy = CopyBitmapToClipboard(hBmp);
    }
    if (showSaveDialog) {
        didSave = SaveBitmapWithDialog(hWnd, hBmp, savedPath);
    } else if (!g_config.save_directory.empty()) {
        didSave = SaveBitmapToConfiguredDirectory(hBmp, savedPath);
    }

    if (outSavedPath) *outSavedPath = savedPath;

    if (g_config.notification) {
        if (didCopy && didSave) {
            ShowTrayNotification(L"SnapCapture", L"截图已复制到剪贴板，并保存到目录。", NIIF_INFO);
        } else if (didSave) {
            ShowTrayNotification(L"SnapCapture", L"截图已保存。", NIIF_INFO);
        } else if (didCopy) {
            ShowTrayNotification(L"SnapCapture", L"截图已复制到剪贴板。", NIIF_INFO);
        } else if (!showSaveDialog) {
            ShowTrayNotification(L"SnapCapture", L"截图输出失败，请检查保存目录或权限。", NIIF_WARNING);
        }
    }

    return didCopy || didSave;
}

} // namespace snap
