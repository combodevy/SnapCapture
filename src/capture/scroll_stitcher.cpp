#include "capture/scroll_stitcher.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace snap {

namespace {

bool MatchStrong(int bestRun, int secondRun, int h) {
    if (bestRun < 8) return false;
    if (bestRun >= h / 8) return true;
    return bestRun >= 24 && bestRun >= 2 * secondRun;
}

} // namespace

void ScrollStitcher::Reset() {
    width_ = 0;
    viewportH_ = 0;
    ignoreSide_ = 0;
    totalH_ = 0;
    stallCount_ = 0;
    strips_.clear();
    stripHeights_.clear();
    canvasSigs_.clear();
    prevFrame_.pixels.clear();
    prevFrame_.sigs.clear();
    prevValid_ = false;
}

void ScrollStitcher::ComputeFrameSigs(const uint8_t* pixels, int height, std::vector<RowSig>& outSigs) const {
    outSigs.resize(static_cast<size_t>(height));
    int usable = width_ - ignoreSide_ * 2;
    int bs = usable > 0 ? std::max(1, usable / kRowBlocks) : 1;
    size_t rowBytes = static_cast<size_t>(width_) * 4;

    for (int y = 0; y < height; ++y) {
        const uint8_t* row = pixels + static_cast<size_t>(y) * rowBytes;
        RowSig& sig = outSigs[static_cast<size_t>(y)];

        // 8-block RGB mean fingerprint: mathematically guaranteed necessary condition
        // for per-pixel |delta| <= kTol (zero false negatives under subpixel anti-aliasing noise).
        for (int k = 0; k < kRowBlocks; ++k) {
            int x0 = ignoreSide_ + k * bs;
            int x1 = (k == kRowBlocks - 1) ? (width_ - ignoreSide_) : std::min(width_ - ignoreSide_, x0 + bs);
            uint32_t sumB = 0, sumG = 0, sumR = 0;
            uint32_t cnt = 0;
            for (int x = x0; x < x1; ++x) {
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

        // Check whether row contains non-flat content (drift or local contrast)
        sig.informative = false;
        if (usable > 4) {
            const uint8_t* p0 = row + static_cast<size_t>(ignoreSide_) * 4;
            const uint8_t* prev = p0;
            int drift = 0, contrast = 0;
            for (int x = ignoreSide_ + 2; x < width_ - ignoreSide_; x += 2) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4;
                int dp = std::abs(static_cast<int>(p[0]) - static_cast<int>(p0[0])) +
                         std::abs(static_cast<int>(p[1]) - static_cast<int>(p0[1])) +
                         std::abs(static_cast<int>(p[2]) - static_cast<int>(p0[2]));
                int dc = std::abs(static_cast<int>(p[0]) - static_cast<int>(prev[0])) +
                         std::abs(static_cast<int>(p[1]) - static_cast<int>(prev[1])) +
                         std::abs(static_cast<int>(p[2]) - static_cast<int>(prev[2]));
                if (dp > 30) ++drift;
                if (dc > 30) ++contrast;
                if (drift >= 2 || contrast >= 3) {
                    sig.informative = true;
                    break;
                }
                prev = p;
            }
        }
    }
}

bool ScrollStitcher::Init(int width, int height, const uint8_t* firstFrameBgra, int stride) {
    Reset();
    if (width < 20 || height < 20 || !firstFrameBgra || stride < width * 4) return false;

    width_ = width;
    viewportH_ = height;
    ignoreSide_ = std::max(16, std::min(width / 3, std::max(50, width / 20)));
    if (width - ignoreSide_ * 2 < 16) {
        ignoreSide_ = std::max(0, width / 6);
    }

    size_t rowBytes = static_cast<size_t>(width_) * 4;
    prevFrame_.pixels.resize(rowBytes * static_cast<size_t>(viewportH_));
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
    size_t rowBytes = static_cast<size_t>(width_) * 4;
    size_t stripBytes = rowBytes * static_cast<size_t>(kStripHeight);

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

bool ScrollStitcher::RowsMatch(const uint8_t* rowA, const RowSig& sigA,
                               const uint8_t* rowB, const RowSig& sigB) const {
    if (!rowA || !rowB) return false;

    constexpr int kTol = 2;
    constexpr int kMeanTol = kTol + 1; // +1 for rounding safety

    // Fast pre-filter with early exit: >2 mismatched block means cannot reach >=6/8 matches
    int meanMismatches = 0;
    for (int k = 0; k < kRowBlocks; ++k) {
        if (std::abs(static_cast<int>(sigA.meanB[k]) - static_cast<int>(sigB.meanB[k])) > kMeanTol ||
            std::abs(static_cast<int>(sigA.meanG[k]) - static_cast<int>(sigB.meanG[k])) > kMeanTol ||
            std::abs(static_cast<int>(sigA.meanR[k]) - static_cast<int>(sigB.meanR[k])) > kMeanTol) {
            if (++meanMismatches > 2) return false;
        }
    }

    // Exact verification with gentle +/-2 per-channel tolerance and early exit (>2 failed blocks)
    int usable = width_ - ignoreSide_ * 2;
    if (usable <= 0) return false;
    int bs = std::max(1, usable / kRowBlocks);
    int blockMismatches = 0;

    for (int k = 0; k < kRowBlocks; ++k) {
        int x0 = ignoreSide_ + k * bs;
        int x1 = (k == kRowBlocks - 1) ? (width_ - ignoreSide_) : std::min(width_ - ignoreSide_, x0 + bs);
        bool ok = true;
        for (int x = x0; x < x1; ++x) {
            const uint8_t* pa = rowA + static_cast<size_t>(x) * 4;
            const uint8_t* pb = rowB + static_cast<size_t>(x) * 4;
            if (std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) > kTol ||
                std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) > kTol ||
                std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2])) > kTol) {
                ok = false;
                break;
            }
        }
        if (!ok && ++blockMismatches > 2) return false;
    }
    return true;
}

bool ScrollStitcher::AlignToCanvas(const FrameBuf& cur, int anchorY,
                                   int& bestCy, int& bestRun, int& secondRun) const {
    bestCy = -1;
    bestRun = 0;
    secondRun = 0;
    int h = viewportH_;
    int matchLimit = h / 2;
    if (anchorY < 0 || anchorY >= totalH_) return false;

    std::vector<int> runOf(static_cast<size_t>(h), 0);
    size_t rowBytes = static_cast<size_t>(width_) * 4;

    for (int cy = h - 1; cy >= 0; --cy) {
        if (bestRun >= matchLimit) break;
        int run = 0;
        for (int y = 0; cy - y >= 0 && anchorY - y >= 0 && run < matchLimit; ++y) {
            int ay = anchorY - y;
            int by = cy - y;
            const uint8_t* a = CanvasRowPtr(ay);
            const uint8_t* b = cur.pixels.data() + static_cast<size_t>(by) * rowBytes;
            if (!RowsMatch(a, canvasSigs_[static_cast<size_t>(ay)], b, cur.sigs[static_cast<size_t>(by)])) {
                break;
            }
            ++run;
        }
        runOf[static_cast<size_t>(cy)] = run;
        if (run > bestRun) {
            bestRun = run;
            bestCy = cy;
        }
    }

    if (bestCy < 0) return false;
    for (int cy = 0; cy < h; ++cy) {
        if (std::abs(cy - bestCy) > 6 && runOf[static_cast<size_t>(cy)] > secondRun) {
            secondRun = runOf[static_cast<size_t>(cy)];
        }
    }
    return true;
}

bool ScrollStitcher::AlignToPrev(const FrameBuf& cur, int anchorP,
                                 int& bestCy, int& bestRun, int& secondRun) const {
    bestCy = -1;
    bestRun = 0;
    secondRun = 0;
    int h = viewportH_;
    int matchLimit = h / 2;
    if (anchorP < 0 || anchorP >= h) return false;

    std::vector<int> runOf(static_cast<size_t>(h), 0);
    size_t rowBytes = static_cast<size_t>(width_) * 4;

    for (int cy = h - 1; cy >= 0; --cy) {
        if (bestRun >= matchLimit) break;
        int run = 0;
        for (int y = 0; cy - y >= 0 && anchorP - y >= 0 && run < matchLimit; ++y) {
            int ay = anchorP - y;
            int by = cy - y;
            const uint8_t* a = prevFrame_.pixels.data() + static_cast<size_t>(ay) * rowBytes;
            const uint8_t* b = cur.pixels.data() + static_cast<size_t>(by) * rowBytes;
            if (!RowsMatch(a, prevFrame_.sigs[static_cast<size_t>(ay)], b, cur.sigs[static_cast<size_t>(by)])) {
                break;
            }
            ++run;
        }
        runOf[static_cast<size_t>(cy)] = run;
        if (run > bestRun) {
            bestRun = run;
            bestCy = cy;
        }
    }

    if (bestCy < 0) return false;
    for (int cy = 0; cy < h; ++cy) {
        if (std::abs(cy - bestCy) > 6 && runOf[static_cast<size_t>(cy)] > secondRun) {
            secondRun = runOf[static_cast<size_t>(cy)];
        }
    }
    return true;
}

bool ScrollStitcher::RunInformative(const std::vector<RowSig>& sigs, int bestCy, int bestRun) const {
    for (int r = bestCy; r > bestCy - bestRun && r >= 0; --r) {
        if (sigs[static_cast<size_t>(r)].informative) return true;
    }
    return false;
}

int ScrollStitcher::ComputeChecksum(const uint8_t* pixels) const {
    long long sum = 0;
    size_t rowBytes = static_cast<size_t>(width_) * 4;
    for (int y = 0; y < viewportH_; y += 16) {
        const uint8_t* row = pixels + static_cast<size_t>(y) * rowBytes;
        for (int x = 0; x < width_; x += 8) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            sum += p[0] + p[1] + p[2];
        }
    }
    return static_cast<int>(sum % 100000);
}

ScrollStitcher::StepResult ScrollStitcher::FeedFrame(const uint8_t* frameBgra, int stride) {
    StepResult res{};
    if (!frameBgra || width_ <= 0 || viewportH_ <= 0 || totalH_ <= 0 || stride < width_ * 4) {
        return res;
    }

    int h = viewportH_;
    size_t rowBytes = static_cast<size_t>(width_) * 4;
    FrameBuf cur;
    cur.pixels.resize(rowBytes * static_cast<size_t>(h));
    for (int y = 0; y < h; ++y) {
        std::memcpy(cur.pixels.data() + static_cast<size_t>(y) * rowBytes,
                    frameBgra + static_cast<size_t>(y) * static_cast<size_t>(stride),
                    rowBytes);
    }
    ComputeFrameSigs(cur.pixels.data(), h, cur.sigs);
    res.checksum = ComputeChecksum(cur.pixels.data());

    int base = std::min(h / 3, std::max(24, h / 10));
    int extMax = h / 3;

    // 1. Primary path: anchor against canvas tail
    int ext = 0;
    while (ext < extMax && ext < totalH_) {
        int ay = totalH_ - 1 - ext;
        int by = h - 1 - ext;
        if (!RowsMatch(CanvasRowPtr(ay), canvasSigs_[static_cast<size_t>(ay)],
                       cur.pixels.data() + static_cast<size_t>(by) * rowBytes, cur.sigs[static_cast<size_t>(by)])) {
            break;
        }
        ++ext;
    }

    int ignoreBottom = std::min(h / 3, base + ext);
    if (ignoreBottom >= totalH_) ignoreBottom = totalH_ - 1;
    int anchorY = totalH_ - ignoreBottom - 1;

    int bestCy = -1, bestRun = 0, secondRun = 0;
    if (AlignToCanvas(cur, anchorY, bestCy, bestRun, secondRun)) {
        int matchHeight = h - 1 - bestCy;
        if (MatchStrong(bestRun, secondRun, h) && matchHeight > ignoreBottom &&
            RunInformative(cur.sigs, bestCy, bestRun)) {
            int added = matchHeight - ignoreBottom;
            TrimRows(ignoreBottom);
            if (AppendRowsFromFrame(cur.pixels.data(), cur.sigs, bestCy + 1, matchHeight)) {
                res.appended = true;
                res.addedRows = added;
                res.diagExt = ext;
                res.diagRun = bestRun;
                res.diagD = added;
                res.diagPath = 1;
            }
        }
    }

    // 2. Relay path: fast scroll recovery anchored against previous frame
    if (!res.appended && prevValid_ && !prevFrame_.pixels.empty()) {
        int extP = 0;
        while (extP < extMax) {
            int ay = h - 1 - extP;
            int by = h - 1 - extP;
            if (!RowsMatch(prevFrame_.pixels.data() + static_cast<size_t>(ay) * rowBytes,
                           prevFrame_.sigs[static_cast<size_t>(ay)],
                           cur.pixels.data() + static_cast<size_t>(by) * rowBytes,
                           cur.sigs[static_cast<size_t>(by)])) {
                break;
            }
            ++extP;
        }
        int t = std::min(h / 3, base + extP);
        int anchorP = h - t - 1;
        int rBestCy = -1, rBestRun = 0, rSecondRun = 0;
        if (AlignToPrev(cur, anchorP, rBestCy, rBestRun, rSecondRun)) {
            int d = anchorP - rBestCy;
            int matchHeight = h - 1 - rBestCy;
            if (d >= 1 && MatchStrong(rBestRun, rSecondRun, h) && matchHeight > t &&
                RunInformative(cur.sigs, rBestCy, rBestRun)) {
                TrimRows(t);
                if (AppendRowsFromFrame(cur.pixels.data(), cur.sigs, rBestCy + 1, matchHeight)) {
                    res.appended = true;
                    res.addedRows = d;
                    res.diagExt = extP;
                    res.diagRun = rBestRun;
                    res.diagD = d;
                    res.diagPath = 2;
                }
            }
        }
    }

    if (!res.appended) {
        res.diagExt = ext;
        res.diagRun = bestRun;
        res.diagD = bestCy >= 0 ? (anchorY - bestCy) : 0;
        res.diagPath = 0;
    }

    prevFrame_ = std::move(cur);
    prevValid_ = res.appended;
    if (res.appended) {
        stallCount_ = 0;
    } else {
        ++stallCount_;
    }

    res.reachedLimit = (totalH_ >= kMaxTotalHeight);
    return res;
}

bool ScrollStitcher::ConsumeIntoBuffer(std::vector<uint8_t>& outBgra, int& outW, int& outH) {
    if (width_ <= 0 || totalH_ <= 0 || strips_.empty()) return false;
    outW = width_;
    outH = totalH_;
    size_t rowBytes = static_cast<size_t>(width_) * 4;
    try {
        outBgra.resize(rowBytes * static_cast<size_t>(totalH_));
    } catch (...) {
        return false;
    }

    int y = 0;
    for (size_t i = 0; i < strips_.size(); ++i) {
        int rows = stripHeights_[i];
        if (rows > 0) {
            std::memcpy(outBgra.data() + static_cast<size_t>(y) * rowBytes,
                        strips_[i].data(),
                        static_cast<size_t>(rows) * rowBytes);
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
    prevValid_ = false;
    return true;
}

} // namespace snap
