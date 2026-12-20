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
#include <gdiplus.h>

#include <cstdint>
#include <memory>
#include <vector>

namespace snap {

// Pure CPU BGRA pixel filters (unit-testable, zero GDI+ dependency)
void PixelateBgra(const uint8_t* src, int srcStride, int w, int h,
                  int blockSize, uint8_t* dst, int dstStride);

// Linear-time O(W*H) 3-pass separable sliding-window box blur approximating true Gaussian blur.
void BoxBlurBgra3Pass(const uint8_t* src, int srcStride, int w, int h,
                      int radius, uint8_t* dst, int dstStride);

// Region-scoped mosaic layer cache (avoids allocating full multi-monitor 4K bitmaps,
// and caches up to 4 (block, style) layers so each stroke preserves its own mosaic parameters).
class MosaicEngine {
public:
    ~MosaicEngine() { Clear(); }

    void BindSource(const uint8_t* bgra, int stride, int width, int height);
    void Clear();

    // Ensure a cached mosaic brush covering at least `neededRect` (clamped to source bounds).
    // Returns nullptr if source is unbound or empty.
    Gdiplus::TextureBrush* GetBrush(const RECT& neededRect, int blockSize, int style, POINT& outOrigin);

private:
    struct CacheEntry {
        RECT region{ 0, 0, 0, 0 };
        int blockSize = 0;
        int style = 0;
        uint64_t lastUsed = 0;
        // Destroy brush BEFORE bitmap (TextureBrush references Bitmap)
        std::unique_ptr<Gdiplus::Bitmap> bitmap;
        std::unique_ptr<Gdiplus::TextureBrush> brush;

        ~CacheEntry() {
            brush.reset();
            bitmap.reset();
        }
    };

    static constexpr size_t kMaxCacheEntries = 4;

    const uint8_t* srcBgra_ = nullptr;
    int srcStride_ = 0;
    int srcW_ = 0;
    int srcH_ = 0;
    uint64_t useCounter_ = 0;
    std::vector<std::unique_ptr<CacheEntry>> cache_;

    std::unique_ptr<CacheEntry> BuildEntry(const RECT& region, int blockSize, int style);
};

} // namespace snap
