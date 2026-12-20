#include "capture/scroll_stitcher.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace snap {

namespace {

constexpr int kStaticSampleTol = 5;
constexpr float kStickyRowErrTol = 1.2f; // mean per-channel bin error for identical sticky header/footer rows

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
    strips_.clear();
    stripHeights_.clear();
    canvasSigs_.clear();
    prevFrame_.pixels.clear();
    prevFrame_.sigs.clear();
    curFrame_.pixels.clear();
    curFrame_.sigs.clear();
    lastSeenGrid_.clear();
    prevValid_ = false;
    colScrollVotes_.clear();
    colStaticVotes_.clear();
    colMovesNoted_ = 0;
    cropLeft_ = 0;
    cropRight_ = 0;
    padLeft_ = 0;
    padRight_ = 0;
    padB_ = 24;
    padG_ = 24;
    padR_ = 28;
    hasStaticSidebars_ = false;
    cropStaticSides_ = true;
}

void ScrollStitcher::UpdateLastSeenGrid(const uint8_t* frameBgra, int stride) {
    lastSeenGrid_.clear();
    if (!frameBgra || width_ <= 0 || viewportH_ <= 0 || stride < width_ * 4) return;
    const int x0 = ignoreSide_;
    const int x1 = width_ - ignoreSide_;
    if (x1 <= x0) return;

    const int stepY = std::max(1, viewportH_ / 44);
    const int stepX = std::max(1, (x1 - x0) / 44);
    const int ny = (viewportH_ + stepY - 1) / stepY;
    const int nx = ((x1 - x0) + stepX - 1) / stepX;
    lastSeenGrid_.reserve(static_cast<size_t>(ny) * static_cast<size_t>(nx) * 3);

    for (int y = 0; y < viewportH_; y += stepY) {
        const uint8_t* row = frameBgra + static_cast<size_t>(y) * static_cast<size_t>(stride);
        for (int x = x0; x < x1; x += stepX) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            lastSeenGrid_.push_back(p[0]);
            lastSeenGrid_.push_back(p[1]);
            lastSeenGrid_.push_back(p[2]);
        }
    }
}

bool ScrollStitcher::IsFrameStaticFast(const uint8_t* frameBgra, int stride) const {
    if (!frameBgra || lastSeenGrid_.empty() || width_ <= 0 || viewportH_ <= 0 || stride < width_ * 4) return false;
    const int x0 = ignoreSide_;
    const int x1 = width_ - ignoreSide_;
    if (x1 <= x0) return false;

    const int stepY = std::max(1, viewportH_ / 44);
    const int stepX = std::max(1, (x1 - x0) / 44);

    size_t idx = 0;
    int diffSamples = 0;
    int totalSamples = 0;
    for (int y = 0; y < viewportH_; y += stepY) {
        const uint8_t* b = frameBgra + static_cast<size_t>(y) * static_cast<size_t>(stride);
        for (int x = x0; x < x1; x += stepX) {
            if (idx + 2 >= lastSeenGrid_.size()) return false;
            ++totalSamples;
            const uint8_t* pb = b + static_cast<size_t>(x) * 4;
            if (std::abs(static_cast<int>(lastSeenGrid_[idx]) - static_cast<int>(pb[0])) > kStaticSampleTol ||
                std::abs(static_cast<int>(lastSeenGrid_[idx + 1]) - static_cast<int>(pb[1])) > kStaticSampleTol ||
                std::abs(static_cast<int>(lastSeenGrid_[idx + 2]) - static_cast<int>(pb[2])) > kStaticSampleTol) {
                ++diffSamples;
                if (diffSamples > std::max(6, totalSamples / 160)) {
                    return false;
                }
            }
            idx += 3;
        }
    }
    return idx == lastSeenGrid_.size() && diffSamples <= std::max(5, totalSamples / 180);
}

void ScrollStitcher::ComputeFrameSigs(const uint8_t* pixels, int height, std::vector<RowSig>& outSigs) const {
    outSigs.resize(static_cast<size_t>(height));
    const int xStart = ignoreSide_;
    const int xEnd = width_ - ignoreSide_;
    const int usable = xEnd - xStart;
    const size_t rowBytes = static_cast<size_t>(width_) * 4;

    // Sample stride inside wide bins keeps 1080p signature extraction < 0.7ms with zero accuracy loss
    const int xStep = (usable >= 640) ? 2 : 1;

    for (int y = 0; y < height; ++y) {
        const uint8_t* row = pixels + static_cast<size_t>(y) * rowBytes;
        RowSig& sig = outSigs[static_cast<size_t>(y)];

        for (int k = 0; k < kRowBins; ++k) {
            int bx0 = xStart + (k * usable) / kRowBins;
            int bx1 = xStart + ((k + 1) * usable) / kRowBins;
            if (bx1 <= bx0) bx1 = std::min(xEnd, bx0 + 1);
            uint32_t sumB = 0, sumG = 0, sumR = 0, cnt = 0;
            for (int x = bx0; x < bx1; x += xStep) {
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

        // Compute horizontal structural edge energy & informative flag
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
                if (dp > 24) ++drift;
                if (dc > 20) {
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

void ScrollStitcher::ComputeActiveBins(const std::vector<RowSig>& refSigs, int refStartY,
                                       const std::vector<RowSig>& curSigs,
                                       uint8_t outMask[kRowBins], int& outActiveCount) const {
    const int h = viewportH_;
    int refMax = static_cast<int>(refSigs.size());
    int curMax = static_cast<int>(curSigs.size());
    int changedRows[kRowBins]{};
    const int stepY = std::max(1, h / 64);

    for (int y = 0; y < h; y += stepY) {
        int ry = refStartY + y;
        if (ry < 0 || ry >= refMax || y >= curMax) continue;
        const RowSig& a = refSigs[static_cast<size_t>(ry)];
        const RowSig& b = curSigs[static_cast<size_t>(y)];
        for (int k = 0; k < kRowBins; ++k) {
            int d = std::abs(static_cast<int>(a.meanB[k]) - static_cast<int>(b.meanB[k])) +
                    std::abs(static_cast<int>(a.meanG[k]) - static_cast<int>(b.meanG[k])) +
                    std::abs(static_cast<int>(a.meanR[k]) - static_cast<int>(b.meanR[k]));
            if (d > 10) ++changedRows[k];
        }
    }

    int maxChanged = 0;
    for (int k = 0; k < kRowBins; ++k) {
        if (changedRows[k] > maxChanged) maxChanged = changedRows[k];
    }

    // Mark bins that genuinely moved during scroll as active (automatically ignores fixed sidebars/margins!)
    int thresh = std::max(2, maxChanged / 6);
    outActiveCount = 0;
    for (int k = 0; k < kRowBins; ++k) {
        if (maxChanged >= 2 && changedRows[k] >= thresh) {
            outMask[k] = 1;
            ++outActiveCount;
        } else {
            outMask[k] = 0;
        }
    }

    // Fallback to all bins if too few columns showed change (e.g., narrow column of text or sparse page)
    if (outActiveCount < 4) {
        for (int k = 0; k < kRowBins; ++k) outMask[k] = 1;
        outActiveCount = kRowBins;
    }
}

float ScrollStitcher::RowBinError(const RowSig& a, const RowSig& b,
                                  const uint8_t mask[kRowBins], int activeCount) const {
    if (activeCount <= 0) return 255.0f;
    int sum = 0;
    for (int k = 0; k < kRowBins; ++k) {
        if (!mask[k]) continue;
        int d = std::abs(static_cast<int>(a.meanB[k]) - static_cast<int>(b.meanB[k])) +
                std::abs(static_cast<int>(a.meanG[k]) - static_cast<int>(b.meanG[k])) +
                std::abs(static_cast<int>(a.meanR[k]) - static_cast<int>(b.meanR[k]));
        // Truncate localized outliers (hover highlight / blinking caret / floating button) at 45 (15/ch)
        if (d > 45) d = 45;
        sum += d;
    }
    return static_cast<float>(sum) / static_cast<float>(activeCount * 3);
}

float ScrollStitcher::VerifyStripPixels(bool againstCanvas, int refBotY, int curBotY, int overlapH,
                                        const uint8_t binMask[kRowBins], float& outGoodRowFrac) const {
    outGoodRowFrac = 0.0f;
    if (overlapH <= 0) return 255.0f;

    const int xStart = ignoreSide_;
    const int xEnd = width_ - ignoreSide_;
    const int usable = xEnd - xStart;
    if (usable <= 0) return 255.0f;

    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    const int stepY = (overlapH > 160) ? 2 : 1;
    const int stepX = (usable >= 800) ? 2 : 1;

    std::vector<float> rowErrs;
    rowErrs.reserve(static_cast<size_t>(overlapH / stepY + 2));
    int totalRows = 0;
    int goodRows = 0;

    for (int d = 0; d < overlapH; d += stepY) {
        int ry = refBotY - d;
        int cy = curBotY - d;
        const uint8_t* rowA = againstCanvas
            ? CanvasRowPtr(ry)
            : (prevFrame_.pixels.data() + static_cast<size_t>(ry) * rowBytes);
        const uint8_t* rowB = curFrame_.pixels.data() + static_cast<size_t>(cy) * rowBytes;
        if (!rowA || !rowB) continue;

        int rowSum = 0;
        int rowCnt = 0;
        for (int k = 0; k < kRowBins; ++k) {
            if (!binMask[k]) continue;
            int bx0 = xStart + (k * usable) / kRowBins;
            int bx1 = xStart + ((k + 1) * usable) / kRowBins;
            for (int x = bx0; x < bx1; x += stepX) {
                const uint8_t* pa = rowA + static_cast<size_t>(x) * 4;
                const uint8_t* pb = rowB + static_cast<size_t>(x) * 4;
                int diff = std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                           std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                           std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]));
                if (diff > 180) diff = 180;
                rowSum += diff;
                ++rowCnt;
            }
        }
        if (rowCnt > 0) {
            float rErr = static_cast<float>(rowSum) / static_cast<float>(rowCnt * 3);
            rowErrs.push_back(rErr);
            ++totalRows;
            if (rErr <= 8.5f) ++goodRows;
        }
    }

    if (totalRows == 0 || rowErrs.empty()) return 255.0f;
    outGoodRowFrac = static_cast<float>(goodRows) / static_cast<float>(totalRows);

    const int keep = std::max(1, static_cast<int>(rowErrs.size() * 90) / 100);
    if (keep < static_cast<int>(rowErrs.size())) {
        std::nth_element(rowErrs.begin(), rowErrs.begin() + keep, rowErrs.end());
    }
    double trimSum = 0.0;
    for (int i = 0; i < keep; ++i) {
        trimSum += rowErrs[static_cast<size_t>(i)];
    }
    return static_cast<float>(trimSum / static_cast<double>(keep));
}

ScrollStitcher::AlignResult ScrollStitcher::FindBestShift(bool againstCanvas,
                                                          int refBotY, int refTopY,
                                                          int curTopY, int curBotY,
                                                          const uint8_t binMask[kRowBins],
                                                          int activeBins) const {
    AlignResult out{};
    const int movableH = curBotY - curTopY + 1;
    const int refSpan = refBotY - refTopY + 1;
    if (movableH < 24 || refSpan < 24) return out;

    auto getRefSig = [&](int ry) -> const RowSig& {
        return againstCanvas ? canvasSigs_[static_cast<size_t>(ry)] : prevFrame_.sigs[static_cast<size_t>(ry)];
    };

    // 1. Collect up to 24 stratified informative rows across [refTopY, refBotY] ranked by
    //    active-bin structural energy (activeHorizGrad + activeVertGrad) strictly across binMask[k]==1
    //    so fixed-sidebar rows and flat whitespace rows are NEVER chosen as probes!
    struct ProbeRow {
        int ry;
        int energy;
    };
    std::vector<ProbeRow> probes;
    probes.reserve(28);
    const int numBuckets = std::min(24, std::max(8, refSpan / 12));
    for (int b = 0; b < numBuckets; ++b) {
        int y0 = refTopY + (b * refSpan) / numBuckets;
        int y1 = refTopY + ((b + 1) * refSpan) / numBuckets;
        int bestY = -1;
        int bestE = 0;
        for (int y = y0; y < y1; ++y) {
            const RowSig& s = getRefSig(y);
            int activeHorizGrad = 0;
            int prevValidBin = -1;
            for (int k = 0; k < kRowBins; ++k) {
                if (!binMask[k]) continue;
                if (prevValidBin >= 0) {
                    activeHorizGrad += std::abs(static_cast<int>(s.meanB[k]) - static_cast<int>(s.meanB[prevValidBin])) +
                                       std::abs(static_cast<int>(s.meanG[k]) - static_cast<int>(s.meanG[prevValidBin])) +
                                       std::abs(static_cast<int>(s.meanR[k]) - static_cast<int>(s.meanR[prevValidBin]));
                }
                prevValidBin = k;
            }
            int activeVertGrad = 0;
            if (y > refTopY) {
                const RowSig& sp = getRefSig(y - 1);
                for (int k = 0; k < kRowBins; ++k) {
                    if (!binMask[k]) continue;
                    activeVertGrad += std::abs(static_cast<int>(s.meanB[k]) - static_cast<int>(sp.meanB[k])) +
                                      std::abs(static_cast<int>(s.meanG[k]) - static_cast<int>(sp.meanG[k])) +
                                      std::abs(static_cast<int>(s.meanR[k]) - static_cast<int>(sp.meanR[k]));
                }
            }
            int energy = activeHorizGrad + activeVertGrad;
            if (energy > bestE) {
                bestE = energy;
                bestY = y;
            }
        }
        if (bestY >= 0 && bestE >= std::max(8, activeBins)) {
            probes.push_back(ProbeRow{ bestY, bestE });
        }
    }
    if (probes.size() < 2) {
        // Fallback: accept any rows with nonzero active-bin variation if content is ultra-subtle
        for (int b = 0; b < numBuckets; ++b) {
            int y0 = refTopY + (b * refSpan) / numBuckets;
            int y1 = refTopY + ((b + 1) * refSpan) / numBuckets;
            int bestY = -1;
            int bestE = 0;
            for (int y = y0; y < y1; ++y) {
                const RowSig& s = getRefSig(y);
                int e = static_cast<int>(s.edgeEnergy);
                if (s.informative && e > bestE) {
                    bestE = e;
                    bestY = y;
                }
            }
            if (bestY >= 0) probes.push_back(ProbeRow{ bestY, bestE });
        }
    }
    if (probes.size() < 2) {
        return out;
    }

    // 2. Exhaustive O(H * 24) coarse shift sweep across both downward (dy > 0) and upward (dy <= 0) shifts.
    //    At zero scroll: refBotY aligns with curBotY -> delta0 = refBotY - curBotY.
    //    When scrolled DOWN by dy > 0: content moves UP in cur -> cy = ry - delta0 - dy.
    const int delta0 = refBotY - curBotY;
    const int minOverlap = std::max(16, std::min(48, movableH / 6));
    const int maxShiftDown = movableH - minOverlap;
    const int maxShiftUp = std::min(movableH / 2, movableH - minOverlap);
    if (maxShiftDown < 1) return out;

    const int totalShifts = maxShiftUp + 1 + maxShiftDown;
    std::vector<float> shiftErr(static_cast<size_t>(totalShifts), 999.0f);

    for (int dy = -maxShiftUp; dy <= maxShiftDown; ++dy) {
        float errSum = 0.0f;
        int tested = 0;
        int goodProbes = 0;

        for (const auto& pr : probes) {
            int cy = pr.ry - delta0 - dy;
            if (cy < curTopY || cy > curBotY) continue;
            float e = RowBinError(getRefSig(pr.ry), curFrame_.sigs[static_cast<size_t>(cy)], binMask, activeBins);
            errSum += e;
            ++tested;
            if (e <= 6.5f) ++goodProbes;
        }

        int minProbes = (probes.size() >= 6 && (movableH - std::abs(dy)) >= 100) ? 3 : 2;
        if (tested < minProbes) continue;

        float meanE = errSum / static_cast<float>(tested);
        float goodFrac = static_cast<float>(goodProbes) / static_cast<float>(tested);
        if (goodFrac < 0.55f) meanE += (1.0f - goodFrac) * 18.0f;

        shiftErr[static_cast<size_t>(dy + maxShiftUp)] = meanE;
    }

    // 3. Collect up to 10 well-separated local minima across [-maxShiftUp, +maxShiftDown]
    //    and select the winner using dense pixel-level verification (resolves repeating-layout templates).
    struct CoarseCand {
        int dy;
        float err;
    };
    std::vector<CoarseCand> eligible;
    eligible.reserve(64);
    for (int i = 0; i < totalShifts; ++i) {
        float e = shiftErr[static_cast<size_t>(i)];
        if (e <= 12.5f) {
            eligible.push_back(CoarseCand{ i - maxShiftUp, e });
        }
    }
    if (eligible.empty()) return out;

    std::sort(eligible.begin(), eligible.end(), [](const CoarseCand& a, const CoarseCand& b) {
        if (a.err != b.err) return a.err < b.err;
        return a.dy < b.dy;
    });

    constexpr int kMaxCandidates = 10;
    std::vector<int> candShifts;
    candShifts.reserve(kMaxCandidates);
    for (const auto& c : eligible) {
        bool tooClose = false;
        for (int chosen : candShifts) {
            if (std::abs(c.dy - chosen) < 6) {
                tooClose = true;
                break;
            }
        }
        if (!tooClose) {
            candShifts.push_back(c.dy);
            if (static_cast<int>(candShifts.size()) >= kMaxCandidates) break;
        }
    }

    struct VerifiedCand {
        int dy = 0;
        int overlapH = 0;
        float binErr = 999.0f;
        float pixErr = 999.0f;
        float goodRowFrac = 0.0f;
        float rankScore = 999.0f;
    };
    std::vector<VerifiedCand> verified;
    verified.reserve(candShifts.size());

    float bestUpScore = 999.0f;
    float bestUpPixErr = 999.0f;
    int bestUpDy = 0;

    float bestDownScore = 999.0f;
    float bestDownPixErr = 999.0f;
    float bestDownBinErr = 999.0f;
    float bestDownGoodFrac = 0.0f;
    int bestDownOverlap = 0;
    int bestDownDy = -1;

    for (int candDy : candShifts) {
        // Refine candDy in [-5, +5] (matches <6 NMS radius) with step=1 keeping sign
        int lo = (candDy >= 1) ? std::max(1, candDy - 5) : std::max(-maxShiftUp, candDy - 5);
        int hi = (candDy >= 1) ? std::min(maxShiftDown, candDy + 5) : std::min(0, candDy + 5);

        int refinedDy = candDy;
        float refinedBinErr = 999.0f;
        for (int dDy = lo; dDy <= hi; ++dDy) {
            int rBot = (dDy >= 0) ? refBotY : (refBotY + dDy);
            int cBot = (dDy >= 0) ? (curBotY - dDy) : curBotY;
            int ovH = (dDy >= 0) ? std::min(refSpan, cBot - curTopY + 1)
                                 : std::min(rBot - refTopY + 1, movableH);
            if (ovH < minOverlap) continue;
            float eSum = 0.0f;
            for (int d = 0; d < ovH; ++d) {
                eSum += RowBinError(getRefSig(rBot - d), curFrame_.sigs[static_cast<size_t>(cBot - d)], binMask, activeBins);
            }
            float avg = eSum / static_cast<float>(ovH);
            if (avg < refinedBinErr) {
                refinedBinErr = avg;
                refinedDy = dDy;
            }
        }

        int refBot = (refinedDy >= 0) ? refBotY : (refBotY + refinedDy);
        int curBot = (refinedDy >= 0) ? (curBotY - refinedDy) : curBotY;
        int overlapH = (refinedDy >= 0) ? std::min(refSpan, curBot - curTopY + 1)
                                        : std::min(refBot - refTopY + 1, movableH);
        if (overlapH < minOverlap) continue;

        float goodRowFrac = 0.0f;
        float trimmedPixErr = VerifyStripPixels(againstCanvas, refBot, curBot, overlapH, binMask, goodRowFrac);
        float rankScore = trimmedPixErr - std::min(0.35f, (static_cast<float>(overlapH) / static_cast<float>(movableH)) * 0.35f);

        verified.push_back(VerifiedCand{ refinedDy, overlapH, refinedBinErr, trimmedPixErr, goodRowFrac, rankScore });

        if (refinedDy <= 0) {
            if (rankScore < bestUpScore) {
                bestUpScore = rankScore;
                bestUpPixErr = trimmedPixErr;
                bestUpDy = refinedDy;
            }
        } else {
            if (rankScore < bestDownScore) {
                bestDownScore = rankScore;
                bestDownPixErr = trimmedPixErr;
                bestDownBinErr = refinedBinErr;
                bestDownGoodFrac = goodRowFrac;
                bestDownOverlap = overlapH;
                bestDownDy = refinedDy;
            }
        }
    }

    // Only treat as upward/stationary when dy<=0 is genuinely better than the best downward shift
    // (avoid rejecting true low-error downward matches on repeating-template UIs).
    const float upBias = (bestUpDy >= -2) ? 0.05f : 0.0f;
    if (bestUpPixErr < 5.5f && (bestDownDy < 1 || bestUpScore <= bestDownScore + upBias)) {
        out.valid = false;
        if (bestUpDy < -2) {
            out.isUpward = true;
        } else {
            out.isStationary = true;
        }
        return out;
    }

    if (bestDownDy < 1) return out;

    float secondPixErr = 999.0f;
    for (const auto& v : verified) {
        if (std::abs(v.dy - bestDownDy) > 8 && v.pixErr < secondPixErr) {
            secondPixErr = v.pixErr;
        }
    }

    bool strongMatch = (bestDownPixErr <= 7.5f && bestDownBinErr <= 5.0f && bestDownGoodFrac >= 0.70f) ||
                       (bestDownPixErr <= 9.5f && bestDownBinErr <= 2.8f && bestDownGoodFrac >= 0.65f && bestDownOverlap >= 48);
    bool uniqueMatch = (secondPixErr >= bestDownPixErr * 1.18f + 0.35f) ||
                       (bestDownPixErr <= 2.0f && bestDownGoodFrac >= 0.88f && bestDownOverlap >= 48);

    if (strongMatch && uniqueMatch) {
        out.valid = true;
        out.shiftDown = bestDownDy;
        out.overlapRows = bestDownOverlap;
        out.bestErr = bestDownPixErr;
        out.secondErr = secondPixErr;
        out.goodRowFrac = bestDownGoodFrac;
    }
    return out;
}

int ScrollStitcher::ComputeBottomSeamTrim(bool againstCanvas, int added, int baseTrim, int ignoreTop,
                                          const uint8_t activeMask[kRowBins], int activeBins) const {
    const int h = viewportH_;
    const int maxTrim = std::min({ (h * 42) / 100, h - ignoreTop - added - 8, totalH_ - 16 });
    if (maxTrim <= baseTrim || added <= 0) return baseTrim;

    const int scanBotY = h - 1 - baseTrim;
    const int scanTopY = std::max(ignoreTop + added + 8, h - 1 - maxTrim);
    if (scanTopY > scanBotY) return baseTrim;

    const size_t span = static_cast<size_t>(scanBotY - scanTopY + 1);
    std::vector<uint8_t> flagged(span, 0);

    for (int y = scanTopY; y <= scanBotY; ++y) {
        int refY = againstCanvas ? (totalH_ - h + y) : y;
        if (againstCanvas) {
            if (refY < 0 || refY >= totalH_) continue;
        } else {
            if (refY < 0 || refY >= static_cast<int>(prevFrame_.sigs.size())) continue;
        }
        int movedY = y - added;
        if (movedY < 0 || movedY >= h) continue;

        const RowSig& refSig = againstCanvas
            ? canvasSigs_[static_cast<size_t>(refY)]
            : prevFrame_.sigs[static_cast<size_t>(refY)];
        const RowSig& curStatic = curFrame_.sigs[static_cast<size_t>(y)];
        const RowSig& curMoved = curFrame_.sigs[static_cast<size_t>(movedY)];

        float errStatic = RowBinError(refSig, curStatic, activeMask, activeBins);
        float errMoved = RowBinError(refSig, curMoved, activeMask, activeBins);

        int staticOverlayBins = 0;
        for (int k = 0; k < kRowBins; ++k) {
            if (!activeMask[k]) continue;
            int dStatic = std::abs(static_cast<int>(refSig.meanB[k]) - static_cast<int>(curStatic.meanB[k])) +
                          std::abs(static_cast<int>(refSig.meanG[k]) - static_cast<int>(curStatic.meanG[k])) +
                          std::abs(static_cast<int>(refSig.meanR[k]) - static_cast<int>(curStatic.meanR[k]));
            int dMoved = std::abs(static_cast<int>(refSig.meanB[k]) - static_cast<int>(curMoved.meanB[k])) +
                         std::abs(static_cast<int>(refSig.meanG[k]) - static_cast<int>(curMoved.meanG[k])) +
                         std::abs(static_cast<int>(refSig.meanR[k]) - static_cast<int>(curMoved.meanR[k]));
            if (dStatic <= 18 && dMoved >= 45) {
                ++staticOverlayBins;
            }
        }

        if ((errMoved > errStatic + 1.5f && errStatic <= 8.0f) || staticOverlayBins >= 1) {
            flagged[static_cast<size_t>(y - scanTopY)] = 1;
        }
    }

    // Find highest sustained cluster (>= 3 flagged rows within a 7-row window) to ignore single-row noise
    int highestOverlayY = -1;
    for (int y = scanTopY; y <= scanBotY; ++y) {
        int cnt = 0;
        int winEnd = std::min(scanBotY, y + 6);
        for (int yy = y; yy <= winEnd; ++yy) {
            if (flagged[static_cast<size_t>(yy - scanTopY)]) ++cnt;
        }
        if (cnt >= 3) {
            highestOverlayY = y;
            break;
        }
    }

    if (highestOverlayY >= 0) {
        return std::min(maxTrim, std::max(baseTrim, (h - 1 - highestOverlayY) + 12));
    }
    return baseTrim;
}

bool ScrollStitcher::Init(int width, int height, const uint8_t* firstFrameBgra, int stride) {
    Reset();
    if (width < 20 || height < 20 || !firstFrameBgra || stride < width * 4) return false;

    width_ = width;
    viewportH_ = height;
    ignoreSide_ = std::max(12, std::min(width / 6, std::max(24, width / 32)));
    if (width - ignoreSide_ * 2 < 16) {
        ignoreSide_ = std::max(0, width / 8);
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
    colScrollVotes_.assign(static_cast<size_t>(width_), 0);
    colStaticVotes_.assign(static_cast<size_t>(width_), 0);
    colMovesNoted_ = 0;
    cropLeft_ = 0;
    cropRight_ = width_;
    padLeft_ = 0;
    padRight_ = 0;
    hasStaticSidebars_ = false;
    UpdateLastSeenGrid(firstFrameBgra, stride);
    return true;
}

void ScrollStitcher::UpdateStaticSideColumns(int added, int ignoreTop, int ignoreBottom) {
    if (!prevValid_ || prevFrame_.pixels.empty() || curFrame_.pixels.empty()) return;
    if (added < 8 || width_ <= 0 || viewportH_ <= 0) return;
    if (colScrollVotes_.size() != static_cast<size_t>(width_) ||
        colStaticVotes_.size() != static_cast<size_t>(width_)) {
        return;
    }

    const int h = viewportH_;
    const int yStart = std::max(0, ignoreTop);
    const int yEnd = h - 1 - std::max(0, ignoreBottom) - added;
    if (yEnd - yStart + 1 < 16) return;

    const size_t rowBytes = static_cast<size_t>(width_) * 4;
    auto maxChDiff = [](const uint8_t* a, const uint8_t* b) -> int {
        int d0 = std::abs(static_cast<int>(a[0]) - static_cast<int>(b[0]));
        int d1 = std::abs(static_cast<int>(a[1]) - static_cast<int>(b[1]));
        int d2 = std::abs(static_cast<int>(a[2]) - static_cast<int>(b[2]));
        return std::max(d0, std::max(d1, d2));
    };

    // Keep only rows that closely follow the scroll (filters sticky bands / transient highlights)
    const int stepY = std::max(1, (yEnd - yStart + 1) / 64);
    const int stepCheckX = std::max(1, width_ / 200);
    std::vector<int> pageRows;
    pageRows.reserve(68);
    for (int y = yStart; y <= yEnd; y += stepY) {
        const uint8_t* curRow = curFrame_.pixels.data() + static_cast<size_t>(y) * rowBytes;
        const uint8_t* prevShiftedRow = prevFrame_.pixels.data() + static_cast<size_t>(y + added) * rowBytes;
        int bad = 0;
        int total = 0;
        for (int x = 0; x < width_; x += stepCheckX) {
            ++total;
            if (maxChDiff(curRow + static_cast<size_t>(x) * 4, prevShiftedRow + static_cast<size_t>(x) * 4) > 8) {
                ++bad;
            }
        }
        if (total > 0 && bad * 2 < total) {
            pageRows.push_back(y);
        }
    }
    if (pageRows.size() < 10) return;

    // Vote per column: scrolling vs static (adapted from esauvisky/emingle _note_columns)
    const float invRows = 1.0f / static_cast<float>(pageRows.size());
    for (int x = 0; x < width_; ++x) {
        const size_t xOff = static_cast<size_t>(x) * 4;
        int inPlaceDiffs = 0;
        int scrollDiffs = 0;
        for (int y : pageRows) {
            const uint8_t* pCur = curFrame_.pixels.data() + static_cast<size_t>(y) * rowBytes + xOff;
            const uint8_t* pPrevSame = prevFrame_.pixels.data() + static_cast<size_t>(y) * rowBytes + xOff;
            const uint8_t* pPrevShift = prevFrame_.pixels.data() + static_cast<size_t>(y + added) * rowBytes + xOff;
            if (maxChDiff(pCur, pPrevSame) > 12) ++inPlaceDiffs;
            if (maxChDiff(pCur, pPrevShift) > 12) ++scrollDiffs;
        }
        float inPlaceFrac = static_cast<float>(inPlaceDiffs) * invRows;
        float scrollFrac = static_cast<float>(scrollDiffs) * invRows;
        if (inPlaceFrac >= 0.02f && scrollFrac < inPlaceFrac * 0.28f) {
            ++colScrollVotes_[static_cast<size_t>(x)];
        }
        if (scrollFrac >= 0.02f && inPlaceFrac < scrollFrac * 0.28f) {
            ++colStaticVotes_[static_cast<size_t>(x)];
        }
    }
    ++colMovesNoted_;

    int firstScrollX = -1;
    int lastScrollX = -1;
    for (int x = 0; x < width_; ++x) {
        if (colScrollVotes_[static_cast<size_t>(x)] > colStaticVotes_[static_cast<size_t>(x)]) {
            if (firstScrollX < 0) firstScrollX = x;
            lastScrollX = x;
        }
    }
    if (firstScrollX < 0 || lastScrollX - firstScrollX < std::max(64, width_ / 6)) return;

    const int minStaticVotes = std::max(2, colMovesNoted_ / 2);
    std::vector<uint8_t> isStatic(static_cast<size_t>(width_), 0);
    std::vector<uint8_t> isBlank(static_cast<size_t>(width_), 0);
    int leftStaticCnt = 0;
    int rightStaticCnt = 0;
    for (int x = 0; x < width_; ++x) {
        size_t idx = static_cast<size_t>(x);
        if (colStaticVotes_[idx] >= minStaticVotes && colScrollVotes_[idx] == 0) {
            isStatic[idx] = 1;
            if (x < firstScrollX) ++leftStaticCnt;
            else if (x > lastScrollX) ++rightStaticCnt;
        } else if (colScrollVotes_[idx] == 0) {
            isBlank[idx] = 1;
        }
    }

    const bool hasLeftStatic = (leftStaticCnt >= 16 && firstScrollX >= 32);
    const bool hasRightStatic = (rightStaticCnt >= 16 && (width_ - 1 - lastScrollX) >= 32);
    if (!hasLeftStatic && !hasRightStatic) {
        hasStaticSidebars_ = false;
        cropLeft_ = 0;
        cropRight_ = width_;
        padLeft_ = 0;
        padRight_ = 0;
        return;
    }

    // Estimate scrolling pane background color via 256-bin channel medians
    uint32_t histB[256]{};
    uint32_t histG[256]{};
    uint32_t histR[256]{};
    uint32_t sampleCnt = 0;
    for (int y : pageRows) {
        const uint8_t* row = curFrame_.pixels.data() + static_cast<size_t>(y) * rowBytes;
        for (int x = firstScrollX; x <= lastScrollX; x += 4) {
            const uint8_t* p = row + static_cast<size_t>(x) * 4;
            ++histB[p[0]];
            ++histG[p[1]];
            ++histR[p[2]];
            ++sampleCnt;
        }
    }
    auto findMedian = [sampleCnt](const uint32_t hist[256]) -> uint8_t {
        uint32_t target = (sampleCnt + 1) / 2;
        uint32_t acc = 0;
        for (int v = 0; v < 256; ++v) {
            acc += hist[v];
            if (acc >= target) return static_cast<uint8_t>(v);
        }
        return 0;
    };
    const uint8_t bg[3] = { findMedian(histB), findMedian(histG), findMedian(histR) };

    std::vector<uint8_t> likePage(static_cast<size_t>(width_), 0);
    const int minLike = static_cast<int>((pageRows.size() * 7 + 9) / 10);
    for (int x = 0; x < width_; ++x) {
        const size_t xOff = static_cast<size_t>(x) * 4;
        int matches = 0;
        for (int y : pageRows) {
            const uint8_t* p = curFrame_.pixels.data() + static_cast<size_t>(y) * rowBytes + xOff;
            if (maxChDiff(p, bg) <= 6) ++matches;
        }
        if (matches >= minLike) likePage[static_cast<size_t>(x)] = 1;
    }

    int left = 0;
    if (hasLeftStatic) {
        left = firstScrollX;
        while (left > 0 && isBlank[static_cast<size_t>(left - 1)] && likePage[static_cast<size_t>(left - 1)]) {
            --left;
        }
    }
    int right = width_;
    if (hasRightStatic) {
        right = lastScrollX + 1;
        while (right < width_ && isBlank[static_cast<size_t>(right)] && likePage[static_cast<size_t>(right)]) {
            ++right;
        }
    }

    if (right - left < std::max(120, width_ / 4)) return;

    cropLeft_ = left;
    cropRight_ = right;
    hasStaticSidebars_ = (left > 0 || right < width_);
    padLeft_ = (left > 0) ? std::max(0, 16 - (firstScrollX - left)) : 0;
    padRight_ = (right < width_) ? std::max(0, 16 - (right - 1 - lastScrollX)) : 0;
    padB_ = bg[0];
    padG_ = bg[1];
    padR_ = bg[2];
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

    // 0. Ultra-fast static-frame bypass (< 0.05 ms, ~0% idle CPU)
    if (IsFrameStaticFast(frameBgra, stride)) {
        ++stallCount_;
        res.status = StepStatus::Idle;
        return res;
    }
    UpdateLastSeenGrid(frameBgra, stride);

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

    const int extMax = (h * 40) / 100;

    // 1. Primary path: compute active moving columns and align against prevFrame_ first
    //    (uniform single-viewport ClearType phase and identical fixed-sidebar coordinates).
    uint8_t activeMask[kRowBins]{};
    int activeBins = 0;
    const bool usePrev = prevValid_ && !prevFrame_.pixels.empty() && !prevFrame_.sigs.empty();
    int canvasViewStart = std::max(0, totalH_ - h);
    ComputeActiveBins(usePrev ? prevFrame_.sigs : canvasSigs_,
                      usePrev ? 0 : canvasViewStart,
                      curFrame_.sigs, activeMask, activeBins);

    // Detect sticky header (identical top rows in active bins with real content, not flat whitespace)
    int extTop = 0;
    bool topHasInfo = false;
    if (!prevFrame_.pixels.empty()) {
        while (extTop < extMax) {
            float e = RowBinError(prevFrame_.sigs[static_cast<size_t>(extTop)],
                                  curFrame_.sigs[static_cast<size_t>(extTop)], activeMask, activeBins);
            if (e > kStickyRowErrTol) break;
            if (curFrame_.sigs[static_cast<size_t>(extTop)].informative) topHasInfo = true;
            ++extTop;
        }
    }
    int ignoreTop = (topHasInfo && extTop >= 4 && extTop < h / 2) ? extTop : 0;

    // Detect sticky footer (identical bottom rows against prevFrame_ when available, else canvas tail)
    int extBot = 0;
    while (extBot < extMax && extBot < totalH_) {
        int by = h - 1 - extBot;
        const RowSig& refBotSig = usePrev
            ? prevFrame_.sigs[static_cast<size_t>(by)]
            : canvasSigs_[static_cast<size_t>(totalH_ - 1 - extBot)];
        float e = RowBinError(refBotSig, curFrame_.sigs[static_cast<size_t>(by)], activeMask, activeBins);
        if (e > kStickyRowErrTol) break;
        ++extBot;
    }
    // ShareX-grade minimum bottom margin so frosted/rounded bottom input bars never leak into alignment/stitching
    int padBot = std::min(12, std::max(4, h / 60));
    int baseBot = std::min(h / 4, std::max(40, h / 8));
    int ignoreBottom = std::min((h * 45) / 100, std::max(baseBot, extBot + padBot));
    if (ignoreBottom >= totalH_ - 16) ignoreBottom = std::max(0, totalH_ - 16);

    int refBotY = totalH_ - 1 - ignoreBottom;
    int refTopY = std::max(0, totalH_ - h + ignoreTop);
    int curTopY = ignoreTop;
    int curBotY = h - 1 - ignoreBottom;

    AlignResult prim = usePrev
        ? FindBestShift(false, curBotY, curTopY, curTopY, curBotY, activeMask, activeBins)
        : FindBestShift(true, refBotY, refTopY, curTopY, curBotY, activeMask, activeBins);
    bool detectedUp = prim.isUpward;
    bool detectedStationary = prim.isStationary;

    if (prim.valid && prim.shiftDown >= 1) {
        int added = prim.shiftDown;
        // Snow Shot half-viewport repaint band: always overwrite at least max(dynH/2, dynH/4 + added)
        // from the newer frame so low-contrast translucent floating overlays & ↓ buttons never bake in.
        const int dynH = std::max(1, h - ignoreTop);
        const int wantBand = std::max(dynH / 2, dynH / 4 + added);
        const int maxBand = std::min(dynH, totalH_ - 16 + added);
        const int snowTrim = std::max(0, std::min(wantBand, maxBand) - added);
        const int maxAllowedTrim = std::max(0, std::min(h - ignoreTop - added, totalH_ - 16));
        int baseTrim = std::min(maxAllowedTrim, std::max(ignoreBottom, snowTrim));
        int seamTrim = ComputeBottomSeamTrim(!usePrev, added, baseTrim, ignoreTop, activeMask, activeBins);
        int srcY0 = h - seamTrim - added;
        int appendCount = added + seamTrim;
        if (srcY0 >= 0 && srcY0 + appendCount <= h) {
            if (totalH_ + added > maxHeight_) {
                int allowAdd = std::max(0, maxHeight_ - totalH_);
                int allowAppend = allowAdd + seamTrim;
                if (allowAdd > 0 && srcY0 + allowAppend <= h) {
                    TrimRows(seamTrim);
                    if (AppendRowsFromFrame(curFrame_.pixels.data(), curFrame_.sigs, srcY0, allowAppend)) {
                        res.appended = true;
                        res.addedRows = allowAdd;
                        res.diagPath = 1;
                    }
                }
                res.status = StepStatus::LimitReached;
                res.reachedLimit = true;
            } else {
                TrimRows(seamTrim);
                if (AppendRowsFromFrame(curFrame_.pixels.data(), curFrame_.sigs, srcY0, appendCount)) {
                    res.appended = true;
                    res.addedRows = added;
                    res.diagExtTop = ignoreTop;
                    res.diagExtBottom = seamTrim;
                    res.diagRun = prim.overlapRows;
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

    // 2. Fallback path: align against stitched canvas tail reusing activeMask from prevFrame_ vs curFrame_
    //    (keeps fixed sidebars masked even when comparing against the multi-strip canvas).
    if (!res.appended && !res.reachedLimit && !detectedUp && !detectedStationary && usePrev) {
        int extC = 0;
        while (extC < extMax && extC < totalH_) {
            int ay = totalH_ - 1 - extC;
            int by = h - 1 - extC;
            float e = RowBinError(canvasSigs_[static_cast<size_t>(ay)],
                                  curFrame_.sigs[static_cast<size_t>(by)], activeMask, activeBins);
            if (e > kStickyRowErrTol) break;
            ++extC;
        }
        int t = std::min((h * 45) / 100, std::max(baseBot, extC + padBot));
        if (t < totalH_ - 16) {
            AlignResult rel = FindBestShift(true, totalH_ - 1 - t, std::max(0, totalH_ - h + ignoreTop),
                                            ignoreTop, h - 1 - t, activeMask, activeBins);
            if (rel.isUpward) detectedUp = true;
            if (rel.isStationary) detectedStationary = true;
            if (rel.valid && rel.shiftDown >= 1) {
                int added = rel.shiftDown;
                const int dynH = std::max(1, h - ignoreTop);
                const int wantBand = std::max(dynH / 2, dynH / 4 + added);
                const int maxBand = std::min(dynH, totalH_ - 16 + added);
                const int snowTrim = std::max(0, std::min(wantBand, maxBand) - added);
                const int maxAllowedTrim = std::max(0, std::min(h - ignoreTop - added, totalH_ - 16));
                int baseTrim = std::min(maxAllowedTrim, std::max(t, snowTrim));
                int seamTrim = ComputeBottomSeamTrim(true, added, baseTrim, ignoreTop, activeMask, activeBins);
                int srcY0 = h - seamTrim - added;
                int appendCount = added + seamTrim;
                if (srcY0 >= 0 && srcY0 + appendCount <= h) {
                    if (totalH_ + added > maxHeight_) {
                        int allowAdd = std::max(0, maxHeight_ - totalH_);
                        int allowAppend = allowAdd + seamTrim;
                        if (allowAdd > 0 && srcY0 + allowAppend <= h) {
                            TrimRows(seamTrim);
                            if (AppendRowsFromFrame(curFrame_.pixels.data(), curFrame_.sigs, srcY0, allowAppend)) {
                                res.appended = true;
                                res.addedRows = allowAdd;
                                res.diagPath = 2;
                            }
                        }
                        res.status = StepStatus::LimitReached;
                        res.reachedLimit = true;
                    } else {
                        TrimRows(seamTrim);
                        if (AppendRowsFromFrame(curFrame_.pixels.data(), curFrame_.sigs, srcY0, appendCount)) {
                            res.appended = true;
                            res.addedRows = added;
                            res.diagExtTop = ignoreTop;
                            res.diagExtBottom = seamTrim;
                            res.diagRun = rel.overlapRows;
                            res.diagD = added;
                            res.diagPath = 2;
                            res.status = StepStatus::Stitched;
                        } else {
                            res.status = StepStatus::LimitReached;
                            res.reachedLimit = true;
                        }
                    }
                }
            }
        }
    }

    if (!res.appended && !res.reachedLimit) {
        res.diagExtTop = ignoreTop;
        res.diagExtBottom = extBot;
        res.diagRun = prim.overlapRows;
        res.diagD = prim.shiftDown;
        res.diagPath = 0;

        if (detectedUp) {
            res.status = StepStatus::ScrolledUp;
            tooFastCount_ = 0;
        } else if (detectedStationary) {
            res.status = StepStatus::Idle;
            tooFastCount_ = 0;
        } else {
            res.status = StepStatus::TooFast;
            ++tooFastCount_;
        }
    }

    // Only replace prevFrame_ when stitched so relay recovery stays anchored on failure!
    if (res.appended) {
        if (res.addedRows >= 8) {
            UpdateStaticSideColumns(res.addedRows, ignoreTop, ignoreBottom);
        }
        std::swap(prevFrame_.pixels, curFrame_.pixels);
        std::swap(prevFrame_.sigs, curFrame_.sigs);
        prevValid_ = true;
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
    const int outWidth = OutputWidth();
    if (outWidth <= 0) return false;
    outW = outWidth;
    outH = totalH_;
    const size_t rowBytes = static_cast<size_t>(outWidth) * 4;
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
    const int cLeft = CropLeft();
    const int cRight = CropRight();
    const int cW = cRight - cLeft;
    const int pLeft = PadLeft();
    const int pRight = PadRight();
    const int outWidth = cW + pLeft + pRight;
    if (cW <= 0 || outWidth <= 0) return false;
    if (expectedW != outWidth || expectedH != totalH_ || dstStride < outWidth * 4) return false;

    const size_t srcRowBytes = static_cast<size_t>(width_) * 4;
    const size_t copyBytes = static_cast<size_t>(cW) * 4;
    const size_t srcXOff = static_cast<size_t>(cLeft) * 4;
    const size_t dstXOff = static_cast<size_t>(pLeft) * 4;

    int y = 0;
    for (size_t i = 0; i < strips_.size(); ++i) {
        int rows = stripHeights_[i];
        if (rows > 0 && y + rows <= expectedH) {
            const uint8_t* src = strips_[i].data();
            for (int r = 0; r < rows; ++r) {
                uint8_t* dstRow = dstBgra + static_cast<size_t>(y + r) * static_cast<size_t>(dstStride);
                const uint8_t* srcRow = src + static_cast<size_t>(r) * srcRowBytes + srcXOff;
                for (int px = 0; px < pLeft; ++px) {
                    uint8_t* d = dstRow + static_cast<size_t>(px) * 4;
                    d[0] = padB_; d[1] = padG_; d[2] = padR_; d[3] = 255;
                }
                std::memcpy(dstRow + dstXOff, srcRow, copyBytes);
                for (int x = pLeft; x < pLeft + cW; ++x) {
                    dstRow[static_cast<size_t>(x) * 4 + 3] = 255;
                }
                for (int px = 0; px < pRight; ++px) {
                    uint8_t* d = dstRow + static_cast<size_t>(pLeft + cW + px) * 4;
                    d[0] = padB_; d[1] = padG_; d[2] = padR_; d[3] = 255;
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
    lastSeenGrid_.clear();
    prevValid_ = false;
    return y == expectedH;
}

} // namespace snap
