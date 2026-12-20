#pragma once

#include <cstdint>
#include <vector>

namespace snap {

// Pure in-memory scrolling long-capture stitching engine (zero GDI+/LockBits dependency, fully unit-testable).
// Uses 8-block quantized FNV-1a row signatures for ~30x faster pre-filtering,
// followed by subpixel-noise tolerant verification (|delta| <= 2 per channel, >=6/8 blocks).
class ScrollStitcher {
public:
    static constexpr int kStripHeight = 256;
    static constexpr int kMaxTotalHeight = 20000;
    static constexpr int kRowBlocks = 8;

    struct StepResult {
        bool appended = false;
        int addedRows = 0;
        int diagExt = 0;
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
        bool informative = false;
    };

    void Reset();
    bool Init(int width, int height, const uint8_t* firstFrameBgra, int stride);
    StepResult FeedFrame(const uint8_t* frameBgra, int stride);

    int Width() const { return width_; }
    int ViewportHeight() const { return viewportH_; }
    int TotalHeight() const { return totalH_; }
    int StallCount() const { return stallCount_; }

    size_t StripCount() const { return strips_.size(); }
    const uint8_t* StripPixels(size_t idx) const { return strips_[idx].data(); }
    int StripFilledRows(size_t idx) const { return stripHeights_[idx]; }

    // Copy all rows out into contiguous BGRA buffer (stride = width * 4), releasing strips as it goes.
    bool ConsumeIntoBuffer(std::vector<uint8_t>& outBgra, int& outW, int& outH);

private:
    struct FrameBuf {
        std::vector<uint8_t> pixels; // contiguous width * 4 per row
        std::vector<RowSig> sigs;
    };

    int width_ = 0;
    int viewportH_ = 0;
    int ignoreSide_ = 0;
    int totalH_ = 0;
    int stallCount_ = 0;

    std::vector<std::vector<uint8_t>> strips_;
    std::vector<int> stripHeights_;
    std::vector<RowSig> canvasSigs_;

    FrameBuf prevFrame_;
    bool prevValid_ = false;

    void ComputeFrameSigs(const uint8_t* pixels, int height, std::vector<RowSig>& outSigs) const;
    const uint8_t* CanvasRowPtr(int y) const;
    void TrimRows(int count);
    bool AppendRowsFromFrame(const uint8_t* framePixels, const std::vector<RowSig>& frameSigs, int srcY0, int count);

    bool RowsMatch(const uint8_t* rowA, const RowSig& sigA,
                   const uint8_t* rowB, const RowSig& sigB) const;

    bool AlignToCanvas(const FrameBuf& cur, int anchorY, int& bestCy, int& bestRun, int& secondRun) const;
    bool AlignToPrev(const FrameBuf& cur, int anchorP, int& bestCy, int& bestRun, int& secondRun) const;
    bool RunInformative(const std::vector<RowSig>& sigs, int bestCy, int bestRun) const;
    int ComputeChecksum(const uint8_t* pixels) const;
};

} // namespace snap
