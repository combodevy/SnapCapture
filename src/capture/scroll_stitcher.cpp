#include "capture/scroll_stitcher.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace snap {

namespace {

constexpr int kPixelTol = 2;
constexpr int kMeanTol = kPixelTol + 1;
constexpr int kMaxBlockMismatches = 4; // allow up to 4/16 blocks to differ (cursor/hover/scrollbar/subpixel)

bool MatchStrong(int bestRun, int secondRun, int movableH) {
    if (bestRun < 8) return false;
    int thresh = std::max(16, movableH / 8);
    if (bestRun >= thresh) return true;
    return bestRun >= 18 && bestRun >= static_cast<int>(secondRun * 1.8);
}

} // namespace

void ScrollStitcher::Reset() {
    width_ = 0;
    viewportH_ = 0;
    ignoreSide_ = 0;
    maxHeight_ = kMaxTotalHeight;
    totalH_ = 0;
    stallCount_ = 0;
    tooFastCount_ = 0;
    stitchedFrames_ = 0;
    lockedHeaderH_ = 0;
    strips_.clear();
    stripHeights_.clear();
    canvasSigs_.clear();
    prevFrame_.pixels.clear();
    prevFrame_.sigs.clear();
    curFrame_.pixels.clear();
    curFrame_.sigs.clear();
    prevValid_ = false;
}

bool ScrollStitcher::IsFrameStaticFast(const uint8_t* frameBgra, int stride) const {
    if (!frameBgra || prevFrame_.pixels.empty() || width_ <= 0 || viewportH_ <= 0) return false;
    const int x0 = ignoreSide_;
    const int x1 = width_ - ignoreSide_;
    if (x1 <= x0) return false;

    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    const int stepY = std::max(1, viewportH_ / 48); // sample ~48 rows across viewport
    const int stepX = std::max(1, (x1 - x0) / 48);  // sample ~48 columns across usable width

    int diffSamples = 0;
    int totalSamples = 0;
    for (int y = 0; y < viewportH_; y += stepY) {
        const uint8_t* a = prevFrame_.pixels.data() + static_cast<size_t>(y) * rowBytes;
        const uint8_t* b = frameBgra + static_cast<size_t>(y) * static_cast<size_t>(stride);
        for (int x = x0; x < x1; x += stepX) {
            ++totalSamples;
            const uint8_t* pa = a + static_cast<size_t>(x) * 4;
            const uint8_t* pb = b + static_cast<size_t>(x) * 4;
            if (std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) > kPixelTol ||
                std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) > kPixelTol ||
                std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2])) > kPixelTol) {
                ++diffSamples;
                // Allow at most ~0.5% localized jitter (blinking text cursor / tiny clock tick)
                if (diffSamples > std::max(8, totalSamples / 180)) {
                    return false;
                }
            }
        }
    }
    return diffSamples <= std::max(6, totalSamples / 200);
}

void ScrollStitcher::ComputeFrameSigs(const uint8_t* pixels, int height, std::vector<RowSig>& outSigs) const {
    outSigs.resize(static_cast<size_t>(height));
    const int xStart = ignoreSide_;
    const int xEnd = width_ - ignoreSide_;
    const int usable = xEnd - xStart;
    const int bs = usable > 0 ? std::max(1, usable / kRowBlocks) : 1;
    const size_t rowBytes = static_cast<size_t>(width_) * 4;

    for (int y = 0; y < height; ++y) {
        const uint8_t* row = pixels + static_cast<size_t>(y) * rowBytes;
        RowSig& sig = outSigs[static_cast<size_t>(y)];

        // 16-block RGB mean fingerprint: necessary condition for per-pixel |delta| <= kPixelTol
        for (int k = 0; k < kRowBlocks; ++k) {
            int bx0 = xStart + k * bs;
            int bx1 = (k == kRowBlocks - 1) ? xEnd : std::min(xEnd, bx0 + bs);
            uint32_t sumB = 0, sumG = 0, sumR = 0;
            uint32_t cnt = 0;
            for (int x = bx0; x < bx1; ++x) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4;
                sumB += p[0];
                sumG += p[1];
                sumR += p[2];
                ++cnt;
            }
            if (cnt > 0) {
                sig.meanB[k] = static_cast<uint8_t>((sumB + cnt / 2) / cnt);
                sig.meanG[k] = static_cast<uint8_t>((sumG + cnt / 2) / cnt);
                sig.meanR[k] = static_cast<uint8_t>((sumR + cnt / 2) / cnt);
            } else {
                sig.meanB[k] = sig.meanG[k] = sig.meanR[k] = 0;
            }
        }

        // Compute horizontal structural edge energy & informative flag (stride 2px for speed)
        sig.informative = false;
        sig.edgeEnergy = 0;
        if (usable > 4) {
            const uint8_t* p0 = row + static_cast<size_t>(xStart) * 4;
            const uint8_t* prev = p0;
            int drift = 0, contrast = 0;
            uint32_t energy = 0;
            for (int x = xStart + 2; x < xEnd; x += 2) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4;
                int dp = std::abs(static_cast<int>(p[0]) - static_cast<int>(p0[0])) +
                         std::abs(static_cast<int>(p[1]) - static_cast<int>(p0[1])) +
                         std::abs(static_cast<int>(p[2]) - static_cast<int>(p0[2]));
                int dc = std::abs(static_cast<int>(p[0]) - static_cast<int>(prev[0])) +
                         std::abs(static_cast<int>(p[1]) - static_cast<int>(prev[1])) +
                         std::abs(static_cast<int>(p[2]) - static_cast<int>(prev[2]));
                if (dp > 30) ++drift;
                if (dc > 24) {
                    ++contrast;
                    energy += static_cast<uint32_t>(dc);
                }
                prev = p;
            }
            sig.edgeEnergy = energy;
            sig.informative = (drift >= 2 || contrast >= 3);
        }
    }
}

bool ScrollStitcher::Init(int width, int height, const uint8_t* firstFrameBgra, int stride) {
    Reset();
    if (width < 20 || height < 20 || !firstFrameBgra || stride < width * 4) return false;

    width_ = width;
    viewportH_ = height;
    ignoreSide_ = std::max(14, std::min(width / 4, std::max(36, width / 24)));
    if (width - ignoreSide_ * 2 < 16) {
        ignoreSide_ = std::max(0, width / 6);
    }

    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    const size_t budgetRows = kMaxMemoryBytes / std::max<size_t>(1, rowBytes);
    maxHeight_ = std::max(viewportH_ * 2, std::min(kMaxTotalHeight, static_cast<int>(budgetRows)));

    try {
        prevFrame_.pixels.resize(rowBytes * static_cast<size_t>(viewportH_));
        curFrame_.pixels.resize(rowBytes * static_cast<size_t>(viewportH_));
        curFrame_.sigs.resize(static_cast<size_t>(viewportH_));
    } catch (...) {
        Reset();
        return false;
    }

    for (int y = 0; y < viewportH_; ++y) {
        std::memcpy(prevFrame_.pixels.data() + static_cast<size_t>(y) * rowBytes,
                    firstFrameBgra + static_cast<size_t>(y) * static_cast<size_t>(stride),
                    rowBytes);
    }
    ComputeFrameSigs(prevFrame_.pixels.data(), viewportH_, prevFrame_.sigs);

    if (!AppendRowsFromFrame(prevFrame_.pixels.data(), prevFrame_.sigs, 0, viewportH_)) {
        Reset();
        return false;
    }
    prevValid_ = true;
    return true;
}

const uint8_t* ScrollStitcher::CanvasRowPtr(int y) const {
    if (y < 0 || y >= totalH_) return nullptr;
    size_t idx = static_cast<size_t>(y / kStripHeight);
    if (idx >= strips_.size()) return nullptr;
    int localY = y % kStripHeight;
    if (localY >= stripHeights_[idx]) return nullptr;
    return strips_[idx].data() + static_cast<size_t>(localY) * static_cast<size_t>(width_) * 4;
}

void ScrollStitcher::TrimRows(int count) {
    int removed = 0;
    while (count > 0 && !strips_.empty()) {
        size_t last = strips_.size() - 1;
        int take = std::min(count, stripHeights_[last]);
        stripHeights_[last] -= take;
        count -= take;
        removed += take;
        if (stripHeights_[last] == 0) {
            strips_.pop_back();
            stripHeights_.pop_back();
        }
    }
    totalH_ = std::max(0, totalH_ - removed);
    if (static_cast<int>(canvasSigs_.size()) > totalH_) {
        canvasSigs_.resize(static_cast<size_t>(totalH_));
    }
}

bool ScrollStitcher::AppendRowsFromFrame(const uint8_t* framePixels,
                                         const std::vector<RowSig>& frameSigs,
                                         int srcY0, int count) {
    if (!framePixels || count <= 0) return false;
    if (srcY0 < 0 || srcY0 + count > static_cast<int>(frameSigs.size())) return false;

    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    const size_t stripBytes = rowBytes * static_cast<size_t>(kStripHeight);

    // Pre-reserve strip slots & sigs before mutating state so OOM stays clean
    int slotsAvail = strips_.empty() ? 0 : (kStripHeight - stripHeights_.back());
    int extraRows = std::max(0, count - slotsAvail);
    int stripsNeeded = (extraRows + kStripHeight - 1) / kStripHeight;
    try {
        canvasSigs_.reserve(canvasSigs_.size() + static_cast<size_t>(count));
        strips_.reserve(strips_.size() + static_cast<size_t>(stripsNeeded));
        stripHeights_.reserve(stripHeights_.size() + static_cast<size_t>(stripsNeeded));
    } catch (...) {
        return false;
    }

    int remaining = count;
    int sy = srcY0;
    while (remaining > 0) {
        if (strips_.empty() || stripHeights_.back() >= kStripHeight) {
            try {
                strips_.emplace_back(stripBytes);
                stripHeights_.push_back(0);
            } catch (...) {
                return false;
            }
        }
        size_t last = strips_.size() - 1;
        int filled = stripHeights_[last];
        int n = std::min(remaining, kStripHeight - filled);

        std::memcpy(strips_[last].data() + static_cast<size_t>(filled) * rowBytes,
                    framePixels + static_cast<size_t>(sy) * rowBytes,
                    static_cast<size_t>(n) * rowBytes);
        for (int i = 0; i < n; ++i) {
            canvasSigs_.push_back(frameSigs[static_cast<size_t>(sy + i)]);
        }

        stripHeights_[last] = filled + n;
        totalH_ += n;
        sy += n;
        remaining -= n;
    }
    return true;
}

bool ScrollStitcher::RowsMatchCoarse(const RowSig& sigA, const RowSig& sigB, int& outErr) const {
    int mismatches = 0;
    int totalErr = 0;
    for (int k = 0; k < kRowBlocks; ++k) {
        int db = std::abs(static_cast<int>(sigA.meanB[k]) - static_cast<int>(sigB.meanB[k]));
        int dg = std::abs(static_cast<int>(sigA.meanG[k]) - static_cast<int>(sigB.meanG[k]));
        int dr = std::abs(static_cast<int>(sigA.meanR[k]) - static_cast<int>(sigB.meanR[k]));
        totalErr += db + dg + dr;
        if (db > kMeanTol || dg > kMeanTol || dr > kMeanTol) {
            if (++mismatches > kMaxBlockMismatches) {
                outErr = totalErr;
                return false;
            }
        }
    }
    outErr = totalErr;
    return true;
}

bool ScrollStitcher::RowsMatchExact(const uint8_t* rowA, const RowSig& sigA,
                                    const uint8_t* rowB, const RowSig& sigB) const {
    if (!rowA || !rowB) return false;
    int coarseErr = 0;
    if (!RowsMatchCoarse(sigA, sigB, coarseErr)) return false;

    const int xStart = ignoreSide_;
    const int xEnd = width_ - ignoreSide_;
    const int usable = xEnd - xStart;
    if (usable <= 0) return false;
    const int bs = std::max(1, usable / kRowBlocks);
    int blockMismatches = 0;

    for (int k = 0; k < kRowBlocks; ++k) {
        int bx0 = xStart + k * bs;
        int bx1 = (k == kRowBlocks - 1) ? xEnd : std::min(xEnd, bx0 + bs);
        bool ok = true;
        for (int x = bx0; x < bx1; ++x) {
            const uint8_t* pa = rowA + static_cast<size_t>(x) * 4;
            const uint8_t* pb = rowB + static_cast<size_t>(x) * 4;
            if (std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) > kPixelTol ||
                std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) > kPixelTol ||
                std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2])) > kPixelTol) {
                ok = false;
                break;
            }
        }
        if (!ok && ++blockMismatches > kMaxBlockMismatches) return false;
    }
    return true;
}

int ScrollStitcher::VerifyMatchRun(bool againstCanvas, int refAnchorY, int refTopBound,
                                   int curY, int curTopBound, int matchLimit) const {
    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    int run = 0;
    for (int d = 0; d < matchLimit; ++d) {
        int ry = refAnchorY - d;
        int cy = curY - d;
        if (ry < refTopBound || cy < curTopBound) break;

        const uint8_t* a = againstCanvas
            ? CanvasRowPtr(ry)
            : (prevFrame_.pixels.data() + static_cast<size_t>(ry) * rowBytes);
        const RowSig& sA = againstCanvas
            ? canvasSigs_[static_cast<size_t>(ry)]
            : prevFrame_.sigs[static_cast<size_t>(ry)];
        const uint8_t* b = curFrame_.pixels.data() + static_cast<size_t>(cy) * rowBytes;
        const RowSig& sB = curFrame_.sigs[static_cast<size_t>(cy)];

        if (!RowsMatchExact(a, sA, b, sB)) break;
        ++run;
    }
    return run;
}

bool ScrollStitcher::AlignRanges(bool againstCanvas,
                                 int refAnchorY, int refTopBound,
                                 int curTopBound, int curBotBound,
                                 int& bestCy, int& bestRun, int& secondRun,
                                 bool& detectedUpward) const {
    bestCy = -1;
    bestRun = 0;
    secondRun = 0;
    detectedUpward = false;

    const int h = viewportH_;
    if (curBotBound <= curTopBound + 8 || refAnchorY < refTopBound + 8) return false;
    const int movableH = curBotBound - curTopBound;
    const int fullSpan = refAnchorY - refTopBound + 1;
    const int matchLimit = std::max(24, std::min(movableH, fullSpan));

    auto getRefSig = [&](int ry) -> const RowSig& {
        return againstCanvas ? canvasSigs_[static_cast<size_t>(ry)] : prevFrame_.sigs[static_cast<size_t>(ry)];
    };

    // 1. Collect up to 8 high-energy informative probe offsets across the entire movable viewport
    //    above refAnchorY so even a huge blank whitespace band at the bottom still anchors on real content!
    struct Probe {
        int offsetFromAnchor; // >= 0
        uint32_t energy;
    };
    const int probeSpan = std::max(1, fullSpan);
    std::vector<Probe> probes;
    probes.reserve(12);
    const int numBuckets = 8;
    for (int b = 0; b < numBuckets; ++b) {
        int off0 = (b * probeSpan) / numBuckets;
        int off1 = ((b + 1) * probeSpan) / numBuckets;
        int bestOff = -1;
        uint32_t bestE = 0;
        for (int off = off0; off < off1; ++off) {
            const RowSig& s = getRefSig(refAnchorY - off);
            if (s.informative && s.edgeEnergy > bestE) {
                bestE = s.edgeEnergy;
                bestOff = off;
            }
        }
        if (bestOff >= 0) {
            probes.push_back(Probe{ bestOff, bestE });
        }
    }
    if (probes.empty()) {
        // Completely blank / zero-contrast region: cannot align reliably
        return false;
    }

    // 2. O(H * 8) coarse signature sweep across every valid curY in [curTopBound, curBotBound]
    //    Checking ONLY 16-byte cached block means — finishes in ~0.15ms even for 1080p!
    constexpr int kMaxCandidates = 10;
    CandidateShift topCands[kMaxCandidates]{};
    int candCount = 0;

    // Track upward-scroll evidence (when curY > expected stationary position)
    int stationaryCy = againstCanvas ? (h - (totalH_ - refAnchorY)) : refAnchorY;

    for (int cy = curBotBound; cy >= curTopBound; --cy) {
        int hits = 0;
        int errSum = 0;
        int tested = 0;
        bool anchorCoarseOk = false;

        // First check anchor row itself (offset 0) quickly
        int anchorErr = 0;
        anchorCoarseOk = RowsMatchCoarse(getRefSig(refAnchorY), curFrame_.sigs[static_cast<size_t>(cy)], anchorErr);
        if (!anchorCoarseOk) continue;

        for (const auto& pr : probes) {
            int ry = refAnchorY - pr.offsetFromAnchor;
            int ty = cy - pr.offsetFromAnchor;
            if (ty < curTopBound || ry < refTopBound) continue;
            ++tested;
            int e = 0;
            if (RowsMatchCoarse(getRefSig(ry), curFrame_.sigs[static_cast<size_t>(ty)], e)) {
                ++hits;
                errSum += e;
            }
        }

        if (tested == 0 || hits == 0) continue;
        // Require majority of available informative probes to match coarsely
        if (hits * 2 < tested) continue;

        // Check if this strongly points to upward scroll (curY > stationaryCy + 3)
        if (cy > stationaryCy + 3 && hits == tested) {
            detectedUpward = true;
        }

        // Insert into top-K candidate list (preferring higher hit count, lower error, and non-adjacent peaks)
        int score = hits * 1000 - errSum / std::max(1, hits);
        if (candCount < kMaxCandidates) {
            topCands[candCount++] = CandidateShift{ cy, score, errSum };
        } else {
            int worstIdx = 0;
            for (int i = 1; i < candCount; ++i) {
                if (topCands[i].score < topCands[worstIdx].score) worstIdx = i;
            }
            if (score > topCands[worstIdx].score) {
                topCands[worstIdx] = CandidateShift{ cy, score, errSum };
            }
        }
    }

    if (candCount == 0) return false;

    // Sort candidates best-first so early-exit finds exact alignment immediately
    std::sort(topCands, topCands + candCount, [](const CandidateShift& a, const CandidateShift& b) {
        return a.score > b.score;
    });

    // 3. Exact pixel verification ONLY on top candidates (at most 10 candidates -> < 0.8ms total!)
    int verifiedCy[kMaxCandidates]{};
    int verifiedRun[kMaxCandidates]{};
    int vCount = 0;

    for (int i = 0; i < candCount; ++i) {
        int cy = topCands[i].shift;
        int run = VerifyMatchRun(againstCanvas, refAnchorY, refTopBound, cy, curTopBound, matchLimit);
        verifiedCy[vCount] = cy;
        verifiedRun[vCount] = run;
        ++vCount;
        if (run > bestRun) {
            bestRun = run;
            bestCy = cy;
        }
        // If we already verified a rock-solid long run and checked top 3 alternatives, stop early
        if (bestRun >= matchLimit && i >= 3) break;
    }

    if (bestCy < 0 || bestRun == 0) return false;

    for (int i = 0; i < vCount; ++i) {
        if (std::abs(verifiedCy[i] - bestCy) > 6 && verifiedRun[i] > secondRun) {
            secondRun = verifiedRun[i];
        }
    }
    return true;
}

bool ScrollStitcher::RunInformative(const std::vector<RowSig>& sigs, int bestCy, int bestRun) const {
    int infoRows = 0;
    for (int r = bestCy; r > bestCy - bestRun && r >= 0; --r) {
        if (sigs[static_cast<size_t>(r)].informative) {
            if (++infoRows >= 2) return true;
        }
    }
    return infoRows >= 1;
}

int ScrollStitcher::ComputeChecksum(const uint8_t* pixels) const {
    long long sum = 0;
    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    for (int y = 0; y < viewportH_; y += 16) {
        const uint8_t* row = pixels + static_cast<size_t>(y) * rowBytes;
        for (int x = ignoreSide_; x < width_ - ignoreSide_; x += 8) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            sum += p[0] + p[1] + p[2];
        }
    }
    return static_cast<int>(sum % 100000);
}

ScrollStitcher::StepResult ScrollStitcher::FeedFrame(const uint8_t* frameBgra, int stride) {
    StepResult res{};
    if (!frameBgra || width_ <= 0 || viewportH_ <= 0 || totalH_ <= 0 || stride < width_ * 4) {
        res.status = StepStatus::Error;
        return res;
    }

    if (totalH_ >= maxHeight_) {
        res.status = StepStatus::LimitReached;
        res.reachedLimit = true;
        return res;
    }

    // 0. Ultra-fast static-frame bypass (< 0.15 ms, ~0% idle CPU)
    if (IsFrameStaticFast(frameBgra, stride)) {
        ++stallCount_;
        res.status = StepStatus::Idle;
        return res;
    }

    const int h = viewportH_;
    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    if (curFrame_.pixels.size() != rowBytes * static_cast<size_t>(h)) {
        try {
            curFrame_.pixels.resize(rowBytes * static_cast<size_t>(h));
        } catch (...) {
            res.status = StepStatus::Error;
            return res;
        }
    }
    for (int y = 0; y < h; ++y) {
        std::memcpy(curFrame_.pixels.data() + static_cast<size_t>(y) * rowBytes,
                    frameBgra + static_cast<size_t>(y) * static_cast<size_t>(stride),
                    rowBytes);
    }
    ComputeFrameSigs(curFrame_.pixels.data(), h, curFrame_.sigs);
    res.checksum = ComputeChecksum(curFrame_.pixels.data());

    const int baseBot = std::min(h / 4, std::max(18, h / 12));
    const int extMax = h / 3;

    // Detect sticky header (identical top rows between prevFrame & curFrame that contain real UI/content,
    // NOT pure blank white/dark top margin).
    int extTop = 0;
    bool topHasInfo = false;
    if (!prevFrame_.pixels.empty()) {
        while (extTop < extMax) {
            if (!RowsMatchExact(prevFrame_.pixels.data() + static_cast<size_t>(extTop) * rowBytes,
                                prevFrame_.sigs[static_cast<size_t>(extTop)],
                                curFrame_.pixels.data() + static_cast<size_t>(extTop) * rowBytes,
                                curFrame_.sigs[static_cast<size_t>(extTop)])) {
                break;
            }
            if (curFrame_.sigs[static_cast<size_t>(extTop)].informative) topHasInfo = true;
            ++extTop;
        }
    }
    int ignoreTop = (topHasInfo && extTop >= 4 && extTop < h / 2) ? extTop : 0;
    if (ignoreTop > lockedHeaderH_ && ignoreTop <= h / 3) {
        lockedHeaderH_ = ignoreTop;
    }
    int curTopBound = ignoreTop;

    // 1. Primary path: anchor against canvas tail (excluding static bottom bar)
    int extBot = 0;
    while (extBot < extMax && extBot < totalH_) {
        int ay = totalH_ - 1 - extBot;
        int by = h - 1 - extBot;
        if (!RowsMatchExact(CanvasRowPtr(ay), canvasSigs_[static_cast<size_t>(ay)],
                            curFrame_.pixels.data() + static_cast<size_t>(by) * rowBytes,
                            curFrame_.sigs[static_cast<size_t>(by)])) {
            break;
        }
        ++extBot;
    }

    int ignoreBottom = std::min(h / 3, baseBot + extBot);
    if (ignoreBottom >= totalH_ - 8) ignoreBottom = std::max(0, totalH_ - 8);
    int anchorY = totalH_ - ignoreBottom - 1;
    // Ensure we have enough movable region between ignoreTop and ignoreBottom
    int curBotBound = h - 1;
    int refTopBound = std::max(0, totalH_ - h + curTopBound);

    int bestCy = -1, bestRun = 0, secondRun = 0;
    bool detectedUp = false;
    const int movableH = std::max(20, h - curTopBound - ignoreBottom);

    if (AlignRanges(true, anchorY, refTopBound, curTopBound, curBotBound,
                    bestCy, bestRun, secondRun, detectedUp)) {
        int matchHeight = h - 1 - bestCy;
        if (MatchStrong(bestRun, secondRun, movableH) && matchHeight > ignoreBottom &&
            RunInformative(curFrame_.sigs, bestCy, bestRun)) {
            int added = matchHeight - ignoreBottom;
            // Enforce maxHeight_ cleanly without exceeding budget
            if (totalH_ + added > maxHeight_) {
                int allowAdd = std::max(0, maxHeight_ - totalH_);
                int allowMatchH = ignoreBottom + allowAdd;
                if (allowAdd > 0 && bestCy + 1 + allowMatchH <= h) {
                    TrimRows(ignoreBottom);
                    if (AppendRowsFromFrame(curFrame_.pixels.data(), curFrame_.sigs, bestCy + 1, allowMatchH)) {
                        res.appended = true;
                        res.addedRows = allowAdd;
                        res.diagPath = 1;
                    }
                }
                res.status = StepStatus::LimitReached;
                res.reachedLimit = true;
            } else {
                TrimRows(ignoreBottom);
                if (AppendRowsFromFrame(curFrame_.pixels.data(), curFrame_.sigs, bestCy + 1, matchHeight)) {
                    res.appended = true;
                    res.addedRows = added;
                    res.diagExtTop = ignoreTop;
                    res.diagExtBottom = extBot;
                    res.diagRun = bestRun;
                    res.diagD = added;
                    res.diagPath = 1;
                    res.status = StepStatus::Stitched;
                } else {
                    res.status = StepStatus::LimitReached;
                    res.reachedLimit = true;
                }
            }
        }
    }

    // 2. Relay path: fast-scroll recovery anchored against previous frame
    if (!res.appended && !res.reachedLimit && prevValid_ && !prevFrame_.pixels.empty()) {
        int extP = 0;
        while (extP < extMax) {
            int ay = h - 1 - extP;
            int by = h - 1 - extP;
            if (!RowsMatchExact(prevFrame_.pixels.data() + static_cast<size_t>(ay) * rowBytes,
                                prevFrame_.sigs[static_cast<size_t>(ay)],
                                curFrame_.pixels.data() + static_cast<size_t>(by) * rowBytes,
                                curFrame_.sigs[static_cast<size_t>(by)])) {
                break;
            }
            ++extP;
        }
        int t = std::min(h / 3, baseBot + extP);
        int anchorP = h - t - 1;
        int rBestCy = -1, rBestRun = 0, rSecondRun = 0;
        bool rUp = false;
        if (AlignRanges(false, anchorP, curTopBound, curTopBound, h - 1,
                        rBestCy, rBestRun, rSecondRun, rUp)) {
            int d = anchorP - rBestCy;
            int matchHeight = h - 1 - rBestCy;
            if (d >= 1 && MatchStrong(rBestRun, rSecondRun, movableH) && matchHeight > t &&
                RunInformative(curFrame_.sigs, rBestCy, rBestRun)) {
                if (totalH_ + d > maxHeight_) {
                    int allowAdd = std::max(0, maxHeight_ - totalH_);
                    int allowMatchH = t + allowAdd;
                    if (allowAdd > 0 && rBestCy + 1 + allowMatchH <= h) {
                        TrimRows(t);
                        if (AppendRowsFromFrame(curFrame_.pixels.data(), curFrame_.sigs, rBestCy + 1, allowMatchH)) {
                            res.appended = true;
                            res.addedRows = allowAdd;
                            res.diagPath = 2;
                        }
                    }
                    res.status = StepStatus::LimitReached;
                    res.reachedLimit = true;
                } else {
                    TrimRows(t);
                    if (AppendRowsFromFrame(curFrame_.pixels.data(), curFrame_.sigs, rBestCy + 1, matchHeight)) {
                        res.appended = true;
                        res.addedRows = d;
                        res.diagExtTop = ignoreTop;
                        res.diagExtBottom = extP;
                        res.diagRun = rBestRun;
                        res.diagD = d;
                        res.diagPath = 2;
                        res.status = StepStatus::Stitched;
                    } else {
                        res.status = StepStatus::LimitReached;
                        res.reachedLimit = true;
                    }
                }
            } else if (rUp) {
                detectedUp = true;
            }
        }
    }

    if (!res.appended && !res.reachedLimit) {
        res.diagExtTop = ignoreTop;
        res.diagExtBottom = extBot;
        res.diagRun = bestRun;
        res.diagD = bestCy >= 0 ? (anchorY - bestCy) : 0;
        res.diagPath = 0;

        if (detectedUp) {
            res.status = StepStatus::ScrolledUp;
            tooFastCount_ = 0;
        } else {
            // Content genuinely changed but could not align -> user likely scrolled faster than viewport height
            res.status = StepStatus::TooFast;
            ++tooFastCount_;
        }
    }

    // Swap buffers (zero allocation!)
    std::swap(prevFrame_.pixels, curFrame_.pixels);
    std::swap(prevFrame_.sigs, curFrame_.sigs);
    prevValid_ = res.appended;

    if (res.appended) {
        stallCount_ = 0;
        tooFastCount_ = 0;
        ++stitchedFrames_;
    } else {
        ++stallCount_;
    }

    if (totalH_ >= maxHeight_) {
        res.reachedLimit = true;
        if (res.status == StepStatus::Stitched) {
            res.status = StepStatus::LimitReached;
        }
    }
    return res;
}

bool ScrollStitcher::ConsumeIntoBuffer(std::vector<uint8_t>& outBgra, int& outW, int& outH) {
    if (width_ <= 0 || totalH_ <= 0 || strips_.empty()) return false;
    outW = width_;
    outH = totalH_;
    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    try {
        outBgra.resize(rowBytes * static_cast<size_t>(totalH_));
    } catch (...) {
        return false;
    }

    if (!ConsumeIntoDib(outBgra.data(), static_cast<int>(rowBytes), outW, outH)) {
        outBgra.clear();
        return false;
    }
    return true;
}

bool ScrollStitcher::ConsumeIntoDib(uint8_t* dstBgra, int dstStride, int expectedW, int expectedH) {
    if (!dstBgra || width_ <= 0 || totalH_ <= 0 || strips_.empty()) return false;
    if (expectedW != width_ || expectedH != totalH_ || dstStride < width_ * 4) return false;

    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    int y = 0;
    for (size_t i = 0; i < strips_.size(); ++i) {
        int rows = stripHeights_[i];
        if (rows > 0 && y + rows <= expectedH) {
            const uint8_t* src = strips_[i].data();
            for (int r = 0; r < rows; ++r) {
                uint8_t* dstRow = dstBgra + static_cast<size_t>(y + r) * static_cast<size_t>(dstStride);
                const uint8_t* srcRow = src + static_cast<size_t>(r) * rowBytes;
                std::memcpy(dstRow, srcRow, rowBytes);
                // Ensure opaque alpha across all pixels
                for (int x = 0; x < width_; ++x) {
                    dstRow[static_cast<size_t>(x) * 4 + 3] = 255;
                }
            }
            y += rows;
        }
        strips_[i].clear();
        strips_[i].shrink_to_fit();
    }
    strips_.clear();
    stripHeights_.clear();
    canvasSigs_.clear();
    prevFrame_.pixels.clear();
    prevFrame_.sigs.clear();
    curFrame_.pixels.clear();
    curFrame_.sigs.clear();
    prevValid_ = false;
    return y == expectedH;
}

} // namespace snap
