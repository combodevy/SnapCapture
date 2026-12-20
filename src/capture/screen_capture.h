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

#include <cstdint>
#include <vector>

#include "annotation/mosaic.h"
#include "annotation/shapes.h"

namespace snap {

// Holds a frozen virtual-screen capture backed by 32bpp top-down DIBSections
// for O(1) pixel reads (loupe/color-picker/mosaic) and zero-IPC Z-order window hit testing.
class FrozenScreen {
public:
    ~FrozenScreen() { Release(); }

    bool Capture(HWND excludeOverlay, HWND excludeMain, HWND excludeSettings);
    void Release();

    bool IsValid() const { return sourceDC_ != nullptr && sourceBgra_ != nullptr; }

    int ScreenX() const { return screenX_; }
    int ScreenY() const { return screenY_; }
    int Width() const { return width_; }
    int Height() const { return height_; }

    HDC SourceDC() const { return sourceDC_; }
    HDC MaskedDC() const { return maskedDC_; }
    HDC DoubleBufferDC() const { return doubleBufDC_; }
    HBITMAP SourceBitmap() const { return sourceBmp_; }

    const uint8_t* SourceBgra() const { return sourceBgra_; }
    int SourceStride() const { return width_ * 4; }

    // O(1) direct pixel read in overlay coordinates
    bool GetPixelRgb(int x, int y, uint8_t& outR, uint8_t& outG, uint8_t& outB) const;

    // O(N_windows) pure-memory hit test against Z-order window snapshot captured at freeze time
    bool HitTestWindow(POINT overlayPt, RECT& outRect) const;

    // Crop region + render annotations using the shared renderer, producing an opaque 32bpp HBITMAP
    HBITMAP CropWithAnnotations(const RECT& sel, std::vector<DrawingShape>& shapes, MosaicEngine* mosaic) const;

private:
    void SnapshotVisibleWindows(HWND excludeOverlay, HWND excludeMain, HWND excludeSettings);

    int screenX_ = 0;
    int screenY_ = 0;
    int width_ = 0;
    int height_ = 0;

    HDC sourceDC_ = nullptr;
    HBITMAP sourceBmp_ = nullptr;
    HGDIOBJ oldSourceBmp_ = nullptr;
    uint8_t* sourceBgra_ = nullptr;

    HDC maskedDC_ = nullptr;
    HBITMAP maskedBmp_ = nullptr;
    HGDIOBJ oldMaskedBmp_ = nullptr;
    uint8_t* maskedBgra_ = nullptr;

    HDC doubleBufDC_ = nullptr;
    HBITMAP doubleBufBmp_ = nullptr;
    HGDIOBJ oldDoubleBufBmp_ = nullptr;

    std::vector<RECT> windowRects_;
};

// Helper: create a 32bpp top-down DIBSection and return HBITMAP + raw pixel pointer
HBITMAP CreateTopDownDib32(HDC refDC, int width, int height, uint8_t** outBits);

} // namespace snap
