#include "annotation/mosaic.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace snap {

void PixelateBgra(const uint8_t* src, int srcStride, int w, int h,
                  int blockSize, uint8_t* dst, int dstStride) {
    if (!src || !dst || w <= 0 || h <= 0) return;
    int b = std::max(2, blockSize);

    for (int by = 0; by < h; by += b) {
        int yEnd = std::min(h, by + b);
        for (int bx = 0; bx < w; bx += b) {
            int xEnd = std::min(w, bx + b);
            uint64_t sumB = 0, sumG = 0, sumR = 0;
            uint64_t count = static_cast<uint64_t>(yEnd - by) * static_cast<uint64_t>(xEnd - bx);
            for (int y = by; y < yEnd; ++y) {
                const uint8_t* row = src + static_cast<size_t>(y) * static_cast<size_t>(srcStride);
                for (int x = bx; x < xEnd; ++x) {
                    const uint8_t* p = row + static_cast<size_t>(x) * 4;
                    sumB += p[0];
                    sumG += p[1];
                    sumR += p[2];
                }
            }
            uint8_t avgB = static_cast<uint8_t>((sumB + count / 2) / count);
            uint8_t avgG = static_cast<uint8_t>((sumG + count / 2) / count);
            uint8_t avgR = static_cast<uint8_t>((sumR + count / 2) / count);

            for (int y = by; y < yEnd; ++y) {
                uint8_t* row = dst + static_cast<size_t>(y) * static_cast<size_t>(dstStride);
                for (int x = bx; x < xEnd; ++x) {
                    uint8_t* p = row + static_cast<size_t>(x) * 4;
                    p[0] = avgB;
                    p[1] = avgG;
                    p[2] = avgR;
                    p[3] = 255;
                }
            }
        }
    }
}

namespace {

void BoxBlurHorizontal(const uint8_t* src, uint8_t* dst, int w, int h, int radius) {
    int win = radius * 2 + 1;
    int invHalf = win / 2;
    size_t rowBytes = static_cast<size_t>(w) * 4;

    for (int y = 0; y < h; ++y) {
        const uint8_t* sRow = src + static_cast<size_t>(y) * rowBytes;
        uint8_t* dRow = dst + static_cast<size_t>(y) * rowBytes;

        int sumB = 0, sumG = 0, sumR = 0;
        // Initialize window centered at x = 0 with clamped left edge
        for (int k = -radius; k <= radius; ++k) {
            int sx = std::max(0, std::min(w - 1, k));
            const uint8_t* p = sRow + static_cast<size_t>(sx) * 4;
            sumB += p[0];
            sumG += p[1];
            sumR += p[2];
        }

        for (int x = 0; x < w; ++x) {
            uint8_t* dp = dRow + static_cast<size_t>(x) * 4;
            dp[0] = static_cast<uint8_t>((sumB + invHalf) / win);
            dp[1] = static_cast<uint8_t>((sumG + invHalf) / win);
            dp[2] = static_cast<uint8_t>((sumR + invHalf) / win);
            dp[3] = 255;

            int removeX = std::max(0, x - radius);
            int addX = std::min(w - 1, x + radius + 1);
            const uint8_t* pRem = sRow + static_cast<size_t>(removeX) * 4;
            const uint8_t* pAdd = sRow + static_cast<size_t>(addX) * 4;
            sumB += pAdd[0] - pRem[0];
            sumG += pAdd[1] - pRem[1];
            sumR += pAdd[2] - pRem[2];
        }
    }
}

void BoxBlurVertical(const uint8_t* src, uint8_t* dst, int w, int h, int radius) {
    int win = radius * 2 + 1;
    int invHalf = win / 2;
    size_t rowBytes = static_cast<size_t>(w) * 4;

    std::vector<int> sumB(static_cast<size_t>(w), 0);
    std::vector<int> sumG(static_cast<size_t>(w), 0);
    std::vector<int> sumR(static_cast<size_t>(w), 0);

    for (int k = -radius; k <= radius; ++k) {
        int sy = std::max(0, std::min(h - 1, k));
        const uint8_t* sRow = src + static_cast<size_t>(sy) * rowBytes;
        for (int x = 0; x < w; ++x) {
            const uint8_t* p = sRow + static_cast<size_t>(x) * 4;
            sumB[x] += p[0];
            sumG[x] += p[1];
            sumR[x] += p[2];
        }
    }

    for (int y = 0; y < h; ++y) {
        uint8_t* dRow = dst + static_cast<size_t>(y) * rowBytes;
        int removeY = std::max(0, y - radius);
        int addY = std::min(h - 1, y + radius + 1);
        const uint8_t* rRem = src + static_cast<size_t>(removeY) * rowBytes;
        const uint8_t* rAdd = src + static_cast<size_t>(addY) * rowBytes;

        for (int x = 0; x < w; ++x) {
            uint8_t* dp = dRow + static_cast<size_t>(x) * 4;
            dp[0] = static_cast<uint8_t>((sumB[x] + invHalf) / win);
            dp[1] = static_cast<uint8_t>((sumG[x] + invHalf) / win);
            dp[2] = static_cast<uint8_t>((sumR[x] + invHalf) / win);
            dp[3] = 255;

            const uint8_t* pRem = rRem + static_cast<size_t>(x) * 4;
            const uint8_t* pAdd = rAdd + static_cast<size_t>(x) * 4;
            sumB[x] += pAdd[0] - pRem[0];
            sumG[x] += pAdd[1] - pRem[1];
            sumR[x] += pAdd[2] - pRem[2];
        }
    }
}

} // namespace

void BoxBlurBgra3Pass(const uint8_t* src, int srcStride, int w, int h,
                      int radius, uint8_t* dst, int dstStride) {
    if (!src || !dst || w <= 0 || h <= 0) return;
    int r = std::max(1, std::min(radius, 64));

    size_t rowBytes = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> bufA(rowBytes * static_cast<size_t>(h));
    std::vector<uint8_t> bufB(rowBytes * static_cast<size_t>(h));

    for (int y = 0; y < h; ++y) {
        const uint8_t* sRow = src + static_cast<size_t>(y) * static_cast<size_t>(srcStride);
        uint8_t* aRow = bufA.data() + static_cast<size_t>(y) * rowBytes;
        std::memcpy(aRow, sRow, rowBytes);
    }

    // Split total blur across 3 box passes for smooth Gaussian approximation
    int passR[3] = {
        std::max(1, r / 2),
        std::max(1, (r + 1) / 2),
        std::max(1, r / 3)
    };

    for (int p = 0; p < 3; ++p) {
        BoxBlurHorizontal(bufA.data(), bufB.data(), w, h, passR[p]);
        BoxBlurVertical(bufB.data(), bufA.data(), w, h, passR[p]);
    }

    for (int y = 0; y < h; ++y) {
        const uint8_t* aRow = bufA.data() + static_cast<size_t>(y) * rowBytes;
        uint8_t* dRow = dst + static_cast<size_t>(y) * static_cast<size_t>(dstStride);
        std::memcpy(dRow, aRow, rowBytes);
    }
}

void MosaicEngine::BindSource(const uint8_t* bgra, int stride, int width, int height) {
    Clear();
    srcBgra_ = bgra;
    srcStride_ = stride;
    srcW_ = width;
    srcH_ = height;
}

void MosaicEngine::Clear() {
    cache_.clear();
    srcBgra_ = nullptr;
    srcStride_ = 0;
    srcW_ = 0;
    srcH_ = 0;
    useCounter_ = 0;
}

std::unique_ptr<MosaicEngine::CacheEntry> MosaicEngine::BuildEntry(const RECT& region, int blockSize, int style) {
    int w = region.right - region.left;
    int h = region.bottom - region.top;
    if (!srcBgra_ || w <= 0 || h <= 0) return nullptr;

    std::unique_ptr<CacheEntry> entry(new CacheEntry());
    entry->region = region;
    entry->blockSize = blockSize;
    entry->style = style;
    entry->bitmap.reset(new Gdiplus::Bitmap(w, h, PixelFormat32bppARGB));
    if (!entry->bitmap || entry->bitmap->GetLastStatus() != Gdiplus::Ok) {
        return nullptr;
    }

    Gdiplus::Rect lockRect(0, 0, w, h);
    Gdiplus::BitmapData bd{};
    if (entry->bitmap->LockBits(&lockRect, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &bd) != Gdiplus::Ok) {
        return nullptr;
    }

    const uint8_t* srcOffset = srcBgra_ +
                               static_cast<size_t>(region.top) * static_cast<size_t>(srcStride_) +
                               static_cast<size_t>(region.left) * 4;
    if (style == 1) {
        // Map block slider (4..40) to smooth Gaussian blur radius (3..28)
        int radius = std::max(3, (blockSize * 7) / 10);
        BoxBlurBgra3Pass(srcOffset, srcStride_, w, h, radius,
                         static_cast<uint8_t*>(bd.Scan0), bd.Stride);
    } else {
        PixelateBgra(srcOffset, srcStride_, w, h, blockSize,
                     static_cast<uint8_t*>(bd.Scan0), bd.Stride);
    }

    entry->bitmap->UnlockBits(&bd);

    entry->brush.reset(new Gdiplus::TextureBrush(entry->bitmap.get(), Gdiplus::WrapModeClamp));
    if (!entry->brush || entry->brush->GetLastStatus() != Gdiplus::Ok) {
        return nullptr;
    }
    return entry;
}

Gdiplus::TextureBrush* MosaicEngine::GetBrush(const RECT& neededRect, int blockSize, int style, POINT& outOrigin) {
    if (!srcBgra_ || srcW_ <= 0 || srcH_ <= 0) return nullptr;

    int block = std::max(4, blockSize);
    int st = style ? 1 : 0;

    // Clamp & pad slightly (align origin to block grid so pixelate grid never shifts when selection grows)
    int pad = std::max(block * 2, 24);
    RECT req;
    req.left = std::max(0, static_cast<int>(neededRect.left) - pad);
    req.top = std::max(0, static_cast<int>(neededRect.top) - pad);
    req.right = std::min(srcW_, static_cast<int>(neededRect.right) + pad);
    req.bottom = std::min(srcH_, static_cast<int>(neededRect.bottom) + pad);
    if (st == 0) {
        req.left = (req.left / block) * block;
        req.top = (req.top / block) * block;
    }
    if (req.right <= req.left || req.bottom <= req.top) return nullptr;

    // Check existing cache entries matching (block, style) that cover neededRect
    RECT clampedNeed{
        std::max(0, static_cast<int>(neededRect.left)),
        std::max(0, static_cast<int>(neededRect.top)),
        std::min(srcW_, static_cast<int>(neededRect.right)),
        std::min(srcH_, static_cast<int>(neededRect.bottom))
    };

    for (auto& e : cache_) {
        if (e->blockSize == block && e->style == st) {
            if (clampedNeed.left >= e->region.left && clampedNeed.top >= e->region.top &&
                clampedNeed.right <= e->region.right && clampedNeed.bottom <= e->region.bottom) {
                e->lastUsed = ++useCounter_;
                outOrigin = POINT{ e->region.left, e->region.top };
                return e->brush.get();
            }
            // Same (block, style) but region expanded: rebuild covering union
            RECT merged{
                std::min(e->region.left, req.left),
                std::min(e->region.top, req.top),
                std::max(e->region.right, req.right),
                std::max(e->region.bottom, req.bottom)
            };
            if (st == 0) {
                merged.left = (merged.left / block) * block;
                merged.top = (merged.top / block) * block;
            }
            auto rebuilt = BuildEntry(merged, block, st);
            if (!rebuilt) return nullptr;
            rebuilt->lastUsed = ++useCounter_;
            outOrigin = POINT{ rebuilt->region.left, rebuilt->region.top };
            Gdiplus::TextureBrush* raw = rebuilt->brush.get();
            e = std::move(rebuilt);
            return raw;
        }
    }

    // Build a new cache entry and evict LRU if full
    auto created = BuildEntry(req, block, st);
    if (!created) return nullptr;
    created->lastUsed = ++useCounter_;
    outOrigin = POINT{ created->region.left, created->region.top };
    Gdiplus::TextureBrush* raw = created->brush.get();

    if (cache_.size() >= kMaxCacheEntries) {
        auto oldest = std::min_element(cache_.begin(), cache_.end(),
            [](const std::unique_ptr<CacheEntry>& a, const std::unique_ptr<CacheEntry>& b) {
                return a->lastUsed < b->lastUsed;
            });
        *oldest = std::move(created);
    } else {
        cache_.push_back(std::move(created));
    }
    return raw;
}

} // namespace snap
