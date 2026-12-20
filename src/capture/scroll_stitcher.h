#pragma once

#include <cstdint>
#include <vector>

namespace snap {

// Pure in-memory scrolling long-capture stitching engine (zero GDI+/LockBits dependency, fully unit-testable).
// Uses 32-bin RGB row profiles + active moving-column detection + multi-row robust strip registration:
// - Immune to 125%/150% fractional DPI ClearType subpixel text re-rasterization
// - Automatically ignores fixed left/right sidebars, scrollbars, sticky headers, and sticky footers
// - Tolerates localized hover highlights, blinking cursors, and floating buttons without losing lock
// - Zero per-frame heap allocations, <0.05ms static-frame bypass, ~1-2ms active stitching on 1080p
// - Exception-safe memory & height guards (up to 30,000 px / 256 MB)
class ScrollStitcher {
public:
    static constexpr int kStripHeight = 256;
    static constexpr int kMaxTotalHeight = 30000;
    static constexpr size_t kMaxMemoryBytes = 256ull * 1024ull * 1024ull;
    static constexpr int kRowBins = 32;

    enum class StepStatus {
        Idle = 0,          // Frame unchanged (no work needed)
        Stitched,          // New downward rows stitched cleanly
        ScrolledUp,        // User scrolled upward into already-captured content (ignored)
        TooFast,           // Content jumped with no reliable overlap; ask user to scroll back slightly
        LimitReached,      // Height or memory budget reached gracefully
        Error              // Invalid input or allocation failure
    };

    struct StepResult {
        StepStatus status = StepStatus::Idle;
        bool appended = false;
        int addedRows = 0;
        int diagExtTop = 0;
        int diagExtBottom = 0;
        int diagRun = 0;
        int diagD = 0;
        int diagPath = 0; // 0=none, 1=canvas primary, 2=prev-frame relay
        int checksum = 0;
        bool reachedLimit = false;
    };

    struct RowSig {
        uint8_t meanB[kRowBins]{};
        uint8_t meanG[kRowBins]{};
        uint8_t meanR[kRowBins]{};
        uint32_t edgeEnergy = 0;
        bool informative = false;
    };

    void Reset();
    bool Init(int width, int height, const uint8_t* firstFrameBgra, int stride);
    StepResult FeedFrame(const uint8_t* frameBgra, int stride);

    int Width() const { return width_; }
    int ViewportHeight() const { return viewportH_; }
    int TotalHeight() const { return totalH_; }
    int MaxAllowedHeight() const { return maxHeight_; }
    int StallCount() const { return stallCount_; }
    int TooFastCount() const { return tooFastCount_; }
    int StitchedFrames() const { return stitchedFrames_; }

    void SetCropStaticSides(bool enabled) { cropStaticSides_ = enabled; }
    bool CropStaticSides() const { return cropStaticSides_; }
    bool HasStaticSidebars() const { return hasStaticSidebars_; }
    int CropLeft() const { return (cropStaticSides_ && hasStaticSidebars_) ? cropLeft_ : 0; }
    int CropRight() const { return (cropStaticSides_ && hasStaticSidebars_) ? cropRight_ : width_; }
    int PadLeft() const { return (cropStaticSides_ && hasStaticSidebars_) ? padLeft_ : 0; }
    int PadRight() const { return (cropStaticSides_ && hasStaticSidebars_) ? padRight_ : 0; }
    int OutputWidth() const { return (CropRight() - CropLeft()) + PadLeft() + PadRight(); }

    size_t StripCount() const { return strips_.size(); }
    const uint8_t* StripPixels(size_t idx) const { return strips_[idx].data(); }
    int StripFilledRows(size_t idx) const { return stripHeights_[idx]; }

    // Copy all rows out into contiguous BGRA buffer (stride = width * 4), releasing strips as it goes.
    bool ConsumeIntoBuffer(std::vector<uint8_t>& outBgra, int& outW, int& outH);

    // Zero-extra-copy output directly into a caller-allocated 32bpp top-down DIB buffer (sets alpha=255),
    // freeing strips incrementally as rows are copied to keep peak memory minimal.
    bool ConsumeIntoDib(uint8_t* dstBgra, int dstStride, int expectedW, int expectedH);

private:
    struct FrameBuf {
        std::vector<uint8_t> pixels; // contiguous width * 4 per row
        std::vector<RowSig> sigs;
    };

    struct AlignResult {
        bool valid = false;
        bool isUpward = false;
        bool isStationary = false;
        int shiftDown = 0;     // positive = scrolled down by shiftDown rows
        int overlapRows = 0;
        float bestErr = 999.0f;
        float secondErr = 999.0f;
        float goodRowFrac = 0.0f;
    };

    int width_ = 0;
    int viewportH_ = 0;
    int ignoreSide_ = 0;
    int maxHeight_ = kMaxTotalHeight;
    int totalH_ = 0;
    int stallCount_ = 0;
    int tooFastCount_ = 0;
    int stitchedFrames_ = 0;

    std::vector<std::vector<uint8_t>> strips_;
    std::vector<int> stripHeights_;
    std::vector<RowSig> canvasSigs_;

    FrameBuf prevFrame_;
    FrameBuf curFrame_; // reused across FeedFrame() calls (zero per-frame heap allocation)
    std::vector<uint8_t> lastSeenGrid_; // sampled RGB grid of the latest seen frame for fast static-frame bypass
    bool prevValid_ = false;

    std::vector<int> colScrollVotes_;
    std::vector<int> colStaticVotes_;
    int colMovesNoted_ = 0;
    int cropLeft_ = 0;
    int cropRight_ = 0;
    int padLeft_ = 0;
    int padRight_ = 0;
    uint8_t padB_ = 24;
    uint8_t padG_ = 24;
    uint8_t padR_ = 28;
    bool hasStaticSidebars_ = false;
    bool cropStaticSides_ = true;

    void UpdateStaticSideColumns(int added, int ignoreTop, int ignoreBottom);

    void UpdateLastSeenGrid(const uint8_t* frameBgra, int stride);
    bool IsFrameStaticFast(const uint8_t* frameBgra, int stride) const;
    void ComputeFrameSigs(const uint8_t* pixels, int height, std::vector<RowSig>& outSigs) const;
    void ComputeActiveBins(const std::vector<RowSig>& refSigs, int refStartY,
                           const std::vector<RowSig>& curSigs,
                           uint8_t outMask[kRowBins], int& outActiveCount) const;
    float RowBinError(const RowSig& a, const RowSig& b, const uint8_t mask[kRowBins], int activeCount) const;
    float VerifyStripPixels(bool againstCanvas, int refBotY, int curBotY, int overlapH,
                            const uint8_t binMask[kRowBins], float& outGoodRowFrac) const;

    AlignResult FindBestShift(bool againstCanvas,
                              int refBotY, int refTopY,
                              int curTopY, int curBotY,
                              const uint8_t binMask[kRowBins], int activeBins) const;
    int ComputeBottomSeamTrim(bool againstCanvas, int added, int baseTrim, int ignoreTop,
                              const uint8_t activeMask[kRowBins], int activeBins) const;

    const uint8_t* CanvasRowPtr(int y) const;
    void TrimRows(int count);
    bool AppendRowsFromFrame(const uint8_t* framePixels, const std::vector<RowSig>& frameSigs, int srcY0, int count);
    int ComputeChecksum(const uint8_t* pixels) const;
};

} // namespace snap
