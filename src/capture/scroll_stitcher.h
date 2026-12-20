#pragma once

#include <cstdint>
#include <vector>

namespace snap {

// Pure in-memory scrolling long-capture stitching engine (zero GDI+/LockBits dependency, fully unit-testable).
// Key properties:
// - Zero per-frame heap allocations (reuses internal scratch buffers)
// - Sub-millisecond static-frame fast skip (~0% idle CPU)
// - O(H) two-stage coarse-to-fine alignment using 16-block RGB mean fingerprints + high-contrast informative anchors
//   (eliminates O(H^2 * W) stalls on mostly-solid dark/light windows)
// - Automatic sticky header AND sticky footer exclusion
// - Exception-safe memory & height guards (up to 30,000 px / 256 MB budget)
class ScrollStitcher {
public:
    static constexpr int kStripHeight = 256;
    static constexpr int kMaxTotalHeight = 30000;
    static constexpr size_t kMaxMemoryBytes = 256ull * 1024ull * 1024ull;
    static constexpr int kRowBlocks = 16;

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
        uint8_t meanB[kRowBlocks]{};
        uint8_t meanG[kRowBlocks]{};
        uint8_t meanR[kRowBlocks]{};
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

    struct CandidateShift {
        int shift = 0;    // anchorY - cy (positive = scrolled down, negative = scrolled up)
        int score = 0;    // coarse anchor matches
        int err = 0;      // coarse L1 mean error tie-breaker
    };

    int width_ = 0;
    int viewportH_ = 0;
    int ignoreSide_ = 0;
    int maxHeight_ = kMaxTotalHeight;
    int totalH_ = 0;
    int stallCount_ = 0;
    int tooFastCount_ = 0;
    int stitchedFrames_ = 0;
    int lockedHeaderH_ = 0; // detected sticky header height preserved from frame 0

    std::vector<std::vector<uint8_t>> strips_;
    std::vector<int> stripHeights_;
    std::vector<RowSig> canvasSigs_;

    FrameBuf prevFrame_;
    FrameBuf curFrame_; // reused across FeedFrame() calls (zero per-frame heap allocation)
    bool prevValid_ = false;

    bool IsFrameStaticFast(const uint8_t* frameBgra, int stride) const;
    void ComputeFrameSigs(const uint8_t* pixels, int height, std::vector<RowSig>& outSigs) const;
    const uint8_t* CanvasRowPtr(int y) const;
    void TrimRows(int count);
    bool AppendRowsFromFrame(const uint8_t* framePixels, const std::vector<RowSig>& frameSigs, int srcY0, int count);

    bool RowsMatchCoarse(const RowSig& sigA, const RowSig& sigB, int& outErr) const;
    bool RowsMatchExact(const uint8_t* rowA, const RowSig& sigA,
                        const uint8_t* rowB, const RowSig& sigB) const;

    // Fast O(H) coarse-to-fine alignment against either canvas tail or previous frame.
    bool AlignRanges(bool againstCanvas,
                     int refAnchorY, int refTopBound,
                     int curTopBound, int curBotBound,
                     int& bestCy, int& bestRun, int& secondRun,
                     bool& detectedUpward) const;

    int VerifyMatchRun(bool againstCanvas, int refAnchorY, int refTopBound,
                       int curY, int curTopBound, int matchLimit) const;
    bool RunInformative(const std::vector<RowSig>& sigs, int bestCy, int bestRun) const;
    int ComputeChecksum(const uint8_t* pixels) const;
};

} // namespace snap
