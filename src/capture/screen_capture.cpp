#include "capture/screen_capture.h"
#include "annotation/renderer.h"

#include <dwmapi.h>
#include <gdiplus.h>

#include <algorithm>
#include <cstring>

namespace snap {

HBITMAP CreateTopDownDib32(HDC refDC, int width, int height, uint8_t** outBits) {
    if (outBits) *outBits = nullptr;
    if (width <= 0 || height <= 0) return nullptr;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP hBmp = CreateDIBSection(refDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (hBmp && outBits) {
        *outBits = static_cast<uint8_t*>(bits);
    }
    return hBmp;
}

namespace {

struct WindowSnapCtx {
    HWND excludeOverlay;
    HWND excludeMain;
    HWND excludeSettings;
    int screenX;
    int screenY;
    int screenW;
    int screenH;
    std::vector<RECT>* outRects;
};

BOOL CALLBACK EnumWindowsSnapshotProc(HWND hWnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<WindowSnapCtx*>(lParam);
    if (!hWnd || hWnd == ctx->excludeOverlay || hWnd == ctx->excludeMain ||
        hWnd == ctx->excludeSettings || hWnd == GetShellWindow() || hWnd == GetDesktopWindow()) {
        return TRUE;
    }
    if (!IsWindowVisible(hWnd) || IsIconic(hWnd)) {
        return TRUE;
    }

    LONG exStyle = GetWindowLongW(hWnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) {
        return TRUE;
    }

    wchar_t title[256] = {};
    if (GetWindowTextW(hWnd, title, 256) == 0) {
        wchar_t className[256] = {};
        GetClassNameW(hWnd, className, 256);
        if (wcscmp(className, L"Windows.UI.Core.CoreWindow") != 0 &&
            wcscmp(className, L"ApplicationFrameWindow") != 0) {
            return TRUE;
        }
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hWnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return TRUE;
    }

    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(hWnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        if (!GetWindowRect(hWnd, &rc)) return TRUE;
    }
    if (rc.right - rc.left < 40 || rc.bottom - rc.top < 40) {
        return TRUE;
    }

    // Translate to overlay coordinates and clamp to virtual screen bounds
    RECT local{
        std::max(0L, rc.left - ctx->screenX),
        std::max(0L, rc.top - ctx->screenY),
        std::min(static_cast<LONG>(ctx->screenW), rc.right - ctx->screenX),
        std::min(static_cast<LONG>(ctx->screenH), rc.bottom - ctx->screenY)
    };
    if (local.right - local.left >= 20 && local.bottom - local.top >= 20) {
        ctx->outRects->push_back(local);
    }
    return TRUE;
}

} // namespace

void FrozenScreen::SnapshotVisibleWindows(HWND excludeOverlay, HWND excludeMain, HWND excludeSettings) {
    windowRects_.clear();
    WindowSnapCtx ctx{
        excludeOverlay, excludeMain, excludeSettings,
        screenX_, screenY_, width_, height_, &windowRects_
    };
    EnumWindows(EnumWindowsSnapshotProc, reinterpret_cast<LPARAM>(&ctx));
}

bool FrozenScreen::Capture(HWND excludeOverlay, HWND excludeMain, HWND excludeSettings) {
    Release();

    screenX_ = GetSystemMetrics(SM_XVIRTUALSCREEN);
    screenY_ = GetSystemMetrics(SM_YVIRTUALSCREEN);
    width_ = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    height_ = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (width_ <= 0 || height_ <= 0) return false;

    // Snapshot visible top-level windows BEFORE overlay appears (exact Z-order)
    SnapshotVisibleWindows(excludeOverlay, excludeMain, excludeSettings);

    HDC hScreenDC = GetDC(nullptr);
    if (!hScreenDC) return false;

    sourceDC_ = CreateCompatibleDC(hScreenDC);
    sourceBmp_ = CreateTopDownDib32(hScreenDC, width_, height_, &sourceBgra_);
    maskedDC_ = CreateCompatibleDC(hScreenDC);
    maskedBmp_ = CreateTopDownDib32(hScreenDC, width_, height_, &maskedBgra_);
    doubleBufDC_ = CreateCompatibleDC(hScreenDC);
    doubleBufBmp_ = CreateCompatibleBitmap(hScreenDC, width_, height_);

    if (!sourceDC_ || !sourceBmp_ || !sourceBgra_ ||
        !maskedDC_ || !maskedBmp_ || !maskedBgra_ ||
        !doubleBufDC_ || !doubleBufBmp_) {
        ReleaseDC(nullptr, hScreenDC);
        Release();
        return false;
    }

    oldSourceBmp_ = SelectObject(sourceDC_, sourceBmp_);
    oldMaskedBmp_ = SelectObject(maskedDC_, maskedBmp_);
    oldDoubleBufBmp_ = SelectObject(doubleBufDC_, doubleBufBmp_);

    // Capture full virtual screen directly into top-down 32bpp DIB
    BitBlt(sourceDC_, 0, 0, width_, height_, hScreenDC, screenX_, screenY_, SRCCOPY | CAPTUREBLT);
    GdiFlush();
    ReleaseDC(nullptr, hScreenDC);

    // Precompute darkened mask (alpha=105/255 black overlay -> factor 150/255) & normalize source alpha to 255
    const size_t pixelCount = static_cast<size_t>(width_) * static_cast<size_t>(height_);
    uint8_t* s = sourceBgra_;
    uint8_t* m = maskedBgra_;
    constexpr uint32_t kDimMul = 150; // ~59% brightness (same feel as Color(105,0,0,0))
    for (size_t i = 0; i < pixelCount; ++i) {
        uint8_t b = s[0];
        uint8_t g = s[1];
        uint8_t r = s[2];
        s[3] = 255;
        m[0] = static_cast<uint8_t>((static_cast<uint32_t>(b) * kDimMul) >> 8);
        m[1] = static_cast<uint8_t>((static_cast<uint32_t>(g) * kDimMul) >> 8);
        m[2] = static_cast<uint8_t>((static_cast<uint32_t>(r) * kDimMul) >> 8);
        m[3] = 255;
        s += 4;
        m += 4;
    }

    // Initialize double buffer with darkened background
    BitBlt(doubleBufDC_, 0, 0, width_, height_, maskedDC_, 0, 0, SRCCOPY);
    return true;
}

void FrozenScreen::Release() {
    if (doubleBufDC_) {
        if (oldDoubleBufBmp_) SelectObject(doubleBufDC_, oldDoubleBufBmp_);
        DeleteDC(doubleBufDC_);
        doubleBufDC_ = nullptr;
        oldDoubleBufBmp_ = nullptr;
    }
    if (doubleBufBmp_) {
        DeleteObject(doubleBufBmp_);
        doubleBufBmp_ = nullptr;
    }

    if (maskedDC_) {
        if (oldMaskedBmp_) SelectObject(maskedDC_, oldMaskedBmp_);
        DeleteDC(maskedDC_);
        maskedDC_ = nullptr;
        oldMaskedBmp_ = nullptr;
    }
    if (maskedBmp_) {
        DeleteObject(maskedBmp_);
        maskedBmp_ = nullptr;
        maskedBgra_ = nullptr;
    }

    if (sourceDC_) {
        if (oldSourceBmp_) SelectObject(sourceDC_, oldSourceBmp_);
        DeleteDC(sourceDC_);
        sourceDC_ = nullptr;
        oldSourceBmp_ = nullptr;
    }
    if (sourceBmp_) {
        DeleteObject(sourceBmp_);
        sourceBmp_ = nullptr;
        sourceBgra_ = nullptr;
    }

    windowRects_.clear();
    screenX_ = screenY_ = width_ = height_ = 0;
}

bool FrozenScreen::GetPixelRgb(int x, int y, uint8_t& outR, uint8_t& outG, uint8_t& outB) const {
    if (!sourceBgra_ || x < 0 || y < 0 || x >= width_ || y >= height_) return false;
    const uint8_t* p = sourceBgra_ + (static_cast<size_t>(y) * static_cast<size_t>(width_) + static_cast<size_t>(x)) * 4;
    outB = p[0];
    outG = p[1];
    outR = p[2];
    return true;
}

bool FrozenScreen::HitTestWindow(POINT overlayPt, RECT& outRect) const {
    for (const auto& rc : windowRects_) {
        if (overlayPt.x >= rc.left && overlayPt.x < rc.right &&
            overlayPt.y >= rc.top && overlayPt.y < rc.bottom) {
            outRect = rc;
            return true;
        }
    }
    return false;
}

HBITMAP FrozenScreen::CropWithAnnotations(const RECT& sel,
                                          std::vector<DrawingShape>& shapes,
                                          MosaicEngine* mosaic) const {
    if (!IsValid()) return nullptr;
    int x1 = std::max(0L, sel.left);
    int y1 = std::max(0L, sel.top);
    int x2 = std::min(static_cast<LONG>(width_), sel.right);
    int y2 = std::min(static_cast<LONG>(height_), sel.bottom);
    int w = x2 - x1;
    int h = y2 - y1;
    if (w <= 0 || h <= 0) return nullptr;

    HDC hScreenDC = GetDC(nullptr);
    HDC hDstDC = CreateCompatibleDC(hScreenDC);
    uint8_t* dstBits = nullptr;
    HBITMAP hDstBmp = CreateTopDownDib32(hScreenDC, w, h, &dstBits);
    ReleaseDC(nullptr, hScreenDC);

    if (!hDstDC || !hDstBmp || !dstBits) {
        if (hDstDC) DeleteDC(hDstDC);
        if (hDstBmp) DeleteObject(hDstBmp);
        return nullptr;
    }

    HGDIOBJ hOldDst = SelectObject(hDstDC, hDstBmp);
    BitBlt(hDstDC, 0, 0, w, h, sourceDC_, x1, y1, SRCCOPY);

    RECT selClamped{ x1, y1, x2, y2 };
    {
        Gdiplus::Graphics g(hDstDC);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        for (auto& shp : shapes) {
            DrawShape(g, shp, -x1, -y1, mosaic, &selClamped);
        }
    }
    GdiFlush();

    // Ensure opaque alpha across all pixels so PNG & DIB consumers never render transparent artifacts
    const size_t totalPixels = static_cast<size_t>(w) * static_cast<size_t>(h);
    for (size_t i = 0; i < totalPixels; ++i) {
        dstBits[i * 4 + 3] = 255;
    }

    SelectObject(hDstDC, hOldDst);
    DeleteDC(hDstDC);
    return hDstBmp;
}

} // namespace snap
