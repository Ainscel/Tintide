#include "sim/tide_sim.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>

namespace tintide::sim {

namespace {

constexpr float kTwoPi = 6.28318530718f;
constexpr float kMaxDt = 0.10f;
constexpr float kMaxSubstep = 1.0f / 60.0f;
constexpr float kDiffStrength = 12.0f; // Smooth ~2-cell meniscus without flattening localized dipped windows
constexpr std::size_t kMaxPreparedDips = 16;
constexpr int kPigmentSpreadPasses = 6;

float SanitizeFinite(float value, float fallback = 0.0f) noexcept {
    return std::isfinite(value) ? value : fallback;
}

float Clamp01(float value) noexcept {
    return std::clamp(value, 0.0f, 1.0f);
}

float Smoothstep(float e0, float e1, float x) noexcept {
    if (e1 <= e0) {
        return (x >= e1) ? 1.0f : 0.0f;
    }
    const float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

float WrapUnit(float value) noexcept {
    const float wrapped = std::fmod(value, 1.0f);
    return (wrapped < 0.0f) ? (wrapped + 1.0f) : wrapped;
}

float SampleFieldLinear(const std::array<float, kTideSampleCount>& field, float normalizedX) noexcept {
    const float maxIdx = static_cast<float>(kTideSampleCount - 1);
    const float safeX = SanitizeFinite(normalizedX, 0.0f);
    const float f = std::clamp(safeX * maxIdx, 0.0f, maxIdx);
    const std::size_t i0 = static_cast<std::size_t>(f);
    const std::size_t i1 = std::min(kTideSampleCount - 1, i0 + 1);
    const float t = f - static_cast<float>(i0);
    return field[i0] * (1.0f - t) + field[i1] * t;
}

struct PreparedDip {
    float left = 0.0f;
    float right = 0.0f;
    float penPx = 0.0f;
    float tbH = 46.0f;
    float winBottomY = 1.0f;
    float penTarget = 0.0f;
    float vx = 0.0f;
    float vy = 0.0f;
    float bowStrength = 0.0f;
    float bowDir = 0.0f;
    float leadX = 0.5f;
    bool isSnapped = false;
};

} // namespace

TideSim::TideSim(std::uint32_t seed) noexcept
    : rngState_(seed == 0u ? 0x54696E74u : seed) {
    Reset();
}

void TideSim::Reset() noexcept {
    tideH_.fill(0.0f);
    tideV_.fill(0.0f);
    tideNextH_.fill(0.0f);
    tideNextV_.fill(0.0f);
    winInField_.fill(0.0f);
    winOutMask_.fill(0.0f);
    winOutNext_.fill(0.0f);
    simTime_ = 0.0f;
    attached_ = 0.0f;
    shorelineSmooth_ = 1.0f;
    swellCenter_ = 0.28f;
    swellPhase_ = 0.5f;
    drainCenter_ = 0.70f;
    drainPhase_ = 2.0f;
    surgeAge_ = 10.0f;
    calmElapsed_ = 0.0f;
    winOutLife_ = 0.0f;
    wasMaximized_ = false;
    hadActiveDip_ = false;
}

float TideSim::NextRandomUnit() noexcept {
    // Deterministic xorshift32 for reproducible unit tests.
    std::uint32_t x = rngState_;
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    rngState_ = x;
    return static_cast<float>(x & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

void TideSim::TriggerDirectionShift(bool goingUp) noexcept {
    surgeAge_ = 0.0f;
    if (goingUp) {
        swellCenter_ = WrapUnit(swellCenter_ + 0.31f + NextRandomUnit() * 0.38f);
        swellPhase_ = NextRandomUnit() * kTwoPi;
    } else {
        drainCenter_ = WrapUnit(swellCenter_ + 0.35f + NextRandomUnit() * 0.35f);
        drainPhase_ = NextRandomUnit() * kTwoPi;
    }
}

float TideSim::SampleTideAt(float normalizedX) const noexcept {
    return SampleFieldLinear(tideH_, normalizedX);
}

float TideSim::SampleWindowPigmentAt(float normalizedX) const noexcept {
    return SampleFieldLinear(winInField_, normalizedX);
}

float TideSim::SampleOutMaskAt(float normalizedX) const noexcept {
    return SampleFieldLinear(winOutMask_, normalizedX);
}

TideStats TideSim::Step(
    float dt,
    const DesktopSnapshot& snapshot,
    const AppConfig& config,
    RenderFrame& outFrame
) noexcept {
    const float clampedDt = std::clamp(SanitizeFinite(dt, 0.0f), 0.0f, kMaxDt);
    const float laziness = std::clamp(SanitizeFinite(config.laziness, 1.0f), 0.4f, 1.6f);
    const float flowSpeed = std::clamp(SanitizeFinite(config.flowSpeed, 0.28f), 0.1f, 1.0f);
    const float slopeScale = std::clamp(SanitizeFinite(config.tideSlopeWidth, 1.0f), 0.30f, 5.00f);
    const float submergedFullDepth = std::clamp(SanitizeFinite(config.submergedFullDepth, 1.0f), 0.50f, 1.50f);
    const float winStartTide = std::clamp(SanitizeFinite(config.windowPigmentStartTide, 0.45f), 0.20f, 0.70f);
    const float winFullTide = std::max(winStartTide + 0.12f, 0.96f);
    const float outerSlope = 0.08f * slopeScale;
    constexpr float kInnerShoulder = 0.012f;
    constexpr float kAnchorMargin = 0.08f;
    const float defaultTbH = (snapshot.taskbarHeightPx > 1u)
        ? static_cast<float>(snapshot.taskbarHeightPx)
        : 46.0f;

    const bool effectiveMaximized = !snapshot.isUserPaused && snapshot.hasMaximizedWindow;
    const bool effectiveShoreline =
        !snapshot.isUserPaused && config.enableShoreline && (config.shorelineMaxPx > 0);

    // Prepare sanitized multi-window dipped list (only used when not maximized and not user-paused).
    std::array<PreparedDip, kMaxPreparedDips> dips{};
    std::size_t dipCount = 0;
    float maxBowStrength = 0.0f;
    float dominantBowDir = 0.0f;

    if (!snapshot.isUserPaused && !effectiveMaximized) {
        for (const DippedWindow& win : snapshot.dippedWindows) {
            if (dipCount >= kMaxPreparedDips) {
                break;
            }
            const float left = SanitizeFinite(win.left, 0.0f);
            const float right = SanitizeFinite(win.right, 0.0f);
            const float penPx = std::max(0.0f, SanitizeFinite(win.penetrationPx, 0.0f));
            if (right <= left || right < -0.15f || left > 1.15f) {
                continue;
            }
            if (!win.isSnapped && penPx <= 0.0f) {
                continue;
            }

            const float tbH = (std::isfinite(win.taskbarHeightPx) && win.taskbarHeightPx > 1.0f)
                ? win.taskbarHeightPx
                : defaultTbH;
            const float fullDepthPx = std::max(1.0f, tbH * submergedFullDepth);

            // Win11 snapped windows target full height immediately; floating dipped windows reach
            // 100% full height when penetration reaches fullDepthPx (default 1.0 * taskbarHeight).
            const float penTarget = win.isSnapped
                ? 1.0f
                : Smoothstep(0.0f, fullDepthPx, penPx);
            if (penTarget <= 0.001f) {
                continue;
            }

            PreparedDip item{};
            item.left = left;
            item.right = right;
            item.penPx = penPx;
            item.tbH = fullDepthPx;
            item.winBottomY = (win.isSnapped || win.triggerAtTaskbarBottom)
                ? 0.0f
                : Clamp01(1.0f - penPx / tbH);
            item.penTarget = penTarget;
            item.vx = SanitizeFinite(win.vxNormalized, 0.0f);
            item.vy = SanitizeFinite(win.vyPixels, 0.0f);
            item.isSnapped = win.isSnapped;

            // Bow-wave condition:
            // 1) Floating window dipped > 2px into taskbar
            // 2) Horizontal speed > 0.02 taskbar-widths/sec
            // 3) Water at leading edge has risen above window bottom (submerged)
            // 4) User is NOT lifting the window noticeably upward (vy < 0 is upward)
            if (config.enableBowWave && !item.isSnapped && item.penPx > 2.0f) {
                const float speedX = std::abs(item.vx);
                if (speedX > 0.02f) {
                    const float bowDir = (item.vx > 0.0f) ? 1.0f : -1.0f;
                    const float leadX = (bowDir > 0.0f) ? item.right : item.left;
                    const float leadWaterH =
                        0.55f * SampleTideAt(leadX - bowDir * 0.03f) +
                        0.45f * SampleTideAt(leadX);
                    const bool isSubmergedLead = (leadWaterH >= item.winBottomY - 0.06f);
                    const float liftFade = Smoothstep(-55.0f, -8.0f, item.vy);

                    if (isSubmergedLead && liftFade > 0.0f) {
                        item.bowDir = bowDir;
                        item.leadX = leadX;
                        item.bowStrength = std::min(1.0f, (speedX - 0.02f) * 1.65f) * liftFade;
                        if (item.bowStrength > maxBowStrength) {
                            maxBowStrength = item.bowStrength;
                            dominantBowDir = item.bowDir;
                        }
                    }
                }
            }

            dips[dipCount++] = item;
        }
    }

    const bool hasActiveDip = (dipCount > 0);
    if (effectiveMaximized != wasMaximized_) {
        TriggerDirectionShift(effectiveMaximized);
        wasMaximized_ = effectiveMaximized;
        hadActiveDip_ = hasActiveDip;
    } else if (!effectiveMaximized && hasActiveDip != hadActiveDip_) {
        TriggerDirectionShift(hasActiveDip);
        hadActiveDip_ = hasActiveDip;
    } else {
        hadActiveDip_ = hasActiveDip;
    }

    // Substep when dt > 1/60s so 30fps and 60fps tiers evolve identically and stay unconditionally stable.
    const int substeps = (clampedDt > kMaxSubstep + 0.0005f)
        ? static_cast<int>(std::ceil(clampedDt / kMaxSubstep))
        : 1;
    const float subDt = (substeps > 0) ? (clampedDt / static_cast<float>(substeps)) : 0.0f;

    float sumH = 0.0f;
    float maxH = 0.0f;
    float sumAbsV = 0.0f;
    float maxWinTargetLast = 0.0f;
    float maxWinDeltaLast = 0.0f;

    std::array<float, kTideSampleCount> snappedFootprintArr{};
    std::array<float, kTideSampleCount> rawWinSource{};
    std::array<float, kTideSampleCount> spreadBufA{};
    std::array<float, kTideSampleCount> spreadBufB{};
    std::array<float, kTideSampleCount> targetWin{};

    const float pigmentInRate = (0.72f + flowSpeed * 0.65f) / laziness;
    const float pigmentOutRate = (1.30f + flowSpeed * 0.75f) / laziness;

    for (int stepIdx = 0; stepIdx < substeps; ++stepIdx) {
        surgeAge_ += subDt;

        // 1. Advection: gentle rightward river drift + subtle local carry near submerged moving windows.
        const float baseAdvect = std::max(
            0.0f,
            (0.045f + flowSpeed * 0.105f) * static_cast<float>(kTideSampleCount) * subDt
        );

        for (std::size_t i = 0; i < kTideSampleCount; ++i) {
            const float x = static_cast<float>(i) / static_cast<float>(kTideSampleCount - 1);
            float dipAnchor = 0.0f;
            if (!effectiveMaximized) {
                for (std::size_t d = 0; d < dipCount; ++d) {
                    const PreparedDip& w = dips[d];
                    // Anchor full window + both symmetric slopes so rightward base advection does not skew resting flanks.
                    const float l = (w.left <= 0.005f)
                        ? 1.0f
                        : Smoothstep(w.left - outerSlope - kAnchorMargin, w.left - outerSlope, x);
                    const float r = (w.right >= 0.995f)
                        ? 1.0f
                        : (1.0f - Smoothstep(w.right + outerSlope, w.right + outerSlope + kAnchorMargin, x));
                    dipAnchor = std::max(dipAnchor, l * r);
                }
            }
            float localAdvect = baseAdvect * (1.0f - dipAnchor);

            for (std::size_t d = 0; d < dipCount; ++d) {
                const PreparedDip& w = dips[d];
                if (w.bowStrength <= 0.01f) {
                    continue;
                }
                // Apply bow-wave advection strictly at the leading edge and ahead of it so the
                // trailing shoreline and wake behind the moving window ebb at normal speed.
                const float span = std::max(0.01f, w.right - w.left);
                const float ahead = (x - w.leadX) * w.bowDir;
                const float insideReach = std::min(span * 0.55f, 0.12f);
                if (ahead <= -insideReach) {
                    continue;
                }
                const float leadRamp = Smoothstep(-insideReach, -insideReach * 0.15f, ahead);
                const float aheadDecay = (ahead > 0.0f) ? std::exp(-ahead * ahead * 110.0f) : 1.0f;
                const float leadMask = leadRamp * aheadDecay;
                localAdvect += w.bowDir * std::min(0.65f, std::abs(w.vx)) *
                               w.bowStrength * leadMask * 0.42f *
                               static_cast<float>(kTideSampleCount) * subDt;
            }

            const float src = static_cast<float>(i) - localAdvect;
            if (src < 0.0f) {
                // Zero-gradient free boundary: avoid artificial velocity damping / stalling at left edge.
                tideNextH_[i] = tideH_[0];
                tideNextV_[i] = tideV_[0];
            } else if (src > static_cast<float>(kTideSampleCount - 1)) {
                tideNextH_[i] = tideH_[kTideSampleCount - 1];
                tideNextV_[i] = tideV_[kTideSampleCount - 1];
            } else {
                const std::size_t i0 = std::min(
                    kTideSampleCount - 1,
                    static_cast<std::size_t>(std::floor(src))
                );
                const std::size_t i1 = std::min(kTideSampleCount - 1, i0 + 1);
                const float frac = Clamp01(src - static_cast<float>(i0));
                tideNextH_[i] = tideH_[i0] * (1.0f - frac) + tideH_[i1] * frac;
                tideNextV_[i] = tideV_[i0] * (1.0f - frac) + tideV_[i1] * frac;
            }
        }

        // 2. Per-cell target & spring-damper + Laplacian wave diffusion.
        sumH = 0.0f;
        maxH = 0.0f;
        sumAbsV = 0.0f;

        const float risingCenter = WrapUnit(swellCenter_ + surgeAge_ * 0.10f);
        const float fallingCenter = WrapUnit(drainCenter_ + surgeAge_ * 0.08f);
        const bool isLastSubstep = (stepIdx == substeps - 1);

        for (std::size_t i = 0; i < kTideSampleCount; ++i) {
            const float x = static_cast<float>(i) / static_cast<float>(kTideSampleCount - 1);
            const float h = tideNextH_[i];
            const float v = tideNextV_[i];

            float cellTarget = 0.0f;
            float snappedFootprint = 0.0f;
            float timelyBoost = 1.0f;

            if (effectiveMaximized) {
                cellTarget = 1.0f;
                snappedFootprint = 1.0f;
            } else {
                for (std::size_t d = 0; d < dipCount; ++d) {
                    const PreparedDip& w = dips[d];
                    const float leftSlope = (w.left <= 0.005f)
                        ? 1.0f
                        : Smoothstep(w.left - outerSlope, w.left + kInnerShoulder, x);
                    const float rightSlope = (w.right >= 0.995f)
                        ? 1.0f
                        : (1.0f - Smoothstep(w.right - kInnerShoulder, w.right + outerSlope, x));
                    const float footprint = leftSlope * rightSlope;
                    if (w.isSnapped) {
                        snappedFootprint = std::max(snappedFootprint, footprint);
                    }

                    float winTarget = w.penTarget * footprint;

                    // Subtle bow-wave crest ahead of submerged leading edge.
                    if (w.bowStrength > 0.01f) {
                        const float bowCenter = w.leadX + w.bowDir * 0.038f;
                        const float dBow = x - bowCenter;
                        const float bowLobe = std::exp(-dBow * dBow * 260.0f);
                        const float bowBump = bowLobe * w.bowStrength * 0.24f * std::max(0.35f, w.penTarget);
                        winTarget = std::min(1.0f, winTarget + bowBump);

                        const float span = std::max(0.01f, w.right - w.left);
                        const float isLeadingRegion = (w.bowDir > 0.0f)
                            ? (Smoothstep(w.left + span * 0.25f, w.right, x) *
                               (1.0f - Smoothstep(w.right + 0.02f, w.right + 0.11f, x)))
                            : ((1.0f - Smoothstep(w.left, w.left + span * 0.75f, x)) *
                               Smoothstep(w.left - 0.11f, w.left - 0.02f, x));
                        if (winTarget > h) {
                            const float boost = 1.0f + w.bowStrength * (1.55f * isLeadingRegion + 1.85f * bowLobe);
                            timelyBoost = std::max(timelyBoost, boost);
                        }
                    }

                    cellTarget = std::max(cellTarget, winTarget);
                }
            }

            snappedFootprintArr[i] = snappedFootprint;

            const bool isRising = (cellTarget > h);
            const float baseOmega = (isRising ? 2.05f : 1.62f) / laziness;

            float spatialFactor = 1.0f;
            if (isRising) {
                const float d = std::abs(x - risingCenter);
                const float hump = std::exp(-d * d * 7.5f);
                const float ripple = 0.5f + 0.5f * std::sin(x * 5.2f - simTime_ * 0.75f + swellPhase_);
                spatialFactor = (0.64f + 0.52f * hump + 0.24f * ripple) * timelyBoost;
            } else {
                const float d = std::abs(x - fallingCenter);
                const float sink = std::exp(-d * d * 6.5f);
                const float ripple = 0.5f + 0.5f * std::sin(x * 4.6f - simTime_ * 0.60f + drainPhase_);
                spatialFactor = 0.62f + 0.46f * sink + 0.22f * ripple + (1.0f - x) * 0.14f;
            }

            const float omega = baseOmega * spatialFactor;
            const float hL = tideNextH_[i > 0 ? i - 1 : 0];
            const float hR = tideNextH_[i + 1 < kTideSampleCount ? i + 1 : kTideSampleCount - 1];
            const float lap = (hL + hR - 2.0f * h);

            const float springAndDiff = (cellTarget - h) * omega * omega + lap * kDiffStrength;
            float nv = (v + springAndDiff * subDt) / (1.0f + 2.05f * omega * subDt);
            float nh = h + nv * subDt;

            if (!std::isfinite(nh)) {
                nh = cellTarget;
            }
            if (!std::isfinite(nv)) {
                nv = 0.0f;
            }
            if (nh <= 0.0f || (cellTarget <= 0.0f && nh < 0.002f && std::abs(nv) < 0.008f)) {
                nh = 0.0f;
                if (nv < 0.0f || cellTarget <= 0.0f) {
                    nv = 0.0f;
                }
            }
            if (nh >= 1.0f) {
                nh = 1.0f;
                if (nv > 0.0f) {
                    nv = 0.0f;
                }
            }

            tideH_[i] = nh;
            tideV_[i] = nv;

            sumH += nh;
            maxH = std::max(maxH, nh);
            sumAbsV += std::abs(nv);
        }

        // 3. Per-cell window-pigment source, symmetric slope diffusion, and spatial outflow mask.
        float maxRawSource = 0.0f;
        for (std::size_t i = 0; i < kTideSampleCount; ++i) {
            const float x = static_cast<float>(i) / static_cast<float>(kTideSampleCount - 1);
            const float nh = tideH_[i];
            float rawWin = 0.0f;

            if (effectiveMaximized) {
                // Fullscreen: pure wallpaper up to winStartTide, then height-coupled gradual inflow up to winFullTide.
                rawWin = Smoothstep(winStartTide, winFullTide, nh);
            } else {
                for (std::size_t d = 0; d < dipCount; ++d) {
                    const PreparedDip& w = dips[d];
                    const float leftSlope = (w.left <= 0.005f)
                        ? 1.0f
                        : Smoothstep(w.left - outerSlope, w.left + kInnerShoulder, x);
                    const float rightSlope = (w.right >= 0.995f)
                        ? 1.0f
                        : (1.0f - Smoothstep(w.right - kInnerShoulder, w.right + outerSlope, x));
                    const float footprint = leftSlope * rightSlope;
                    if (footprint <= 0.001f) {
                        continue;
                    }

                    if (w.isSnapped) {
                        // Win11 snapped window follows the same height-coupled rule as fullscreen.
                        rawWin = std::max(rawWin, Smoothstep(winStartTide, winFullTide, nh) * footprint);
                    } else {
                        // Floating dipped window: zero pigment until water rises above window bottom;
                        // starts with a small trickle and reaches full 1.0 at/below screen bottom (penPx >= tbH).
                        const float submerge = nh - w.winBottomY;
                        if (submerge > 0.0f) {
                            const float penRatio = Clamp01(w.penPx / w.tbH);
                            const float touchGate = Smoothstep(0.0f, 0.16f, submerge);
                            const float tideFill = Smoothstep(0.18f, 0.96f, nh);
                            const float depthCap = 0.22f + 0.78f * Smoothstep(0.48f, 1.0f, penRatio);
                            rawWin = std::max(rawWin, touchGate * tideFill * depthCap * footprint);
                        }
                    }
                }
            }

            rawWinSource[i] = rawWin;
            maxRawSource = std::max(maxRawSource, rawWin);
        }

        float maxTargetWin = 0.0f;
        if (maxRawSource > 0.001f) {
            spreadBufA = rawWinSource;
            for (int pass = 0; pass < kPigmentSpreadPasses; ++pass) {
                for (std::size_t i = 0; i < kTideSampleCount; ++i) {
                    const float vL = spreadBufA[i > 0 ? i - 1 : 0];
                    const float vC = spreadBufA[i];
                    const float vR = spreadBufA[i + 1 < kTideSampleCount ? i + 1 : kTideSampleCount - 1];
                    // Symmetric smooth pigment diffusion along both slopes.
                    spreadBufB[i] = 0.26f * vL + 0.48f * vC + 0.26f * vR;
                }
                spreadBufA = spreadBufB;
            }
            for (std::size_t i = 0; i < kTideSampleCount; ++i) {
                const float waterGate = Smoothstep(0.05f, 0.28f, tideH_[i]);
                targetWin[i] = std::max(rawWinSource[i], spreadBufA[i] * waterGate);
                maxTargetWin = std::max(maxTargetWin, targetWin[i]);
            }
        } else {
            targetWin.fill(0.0f);
        }

        float maxPrevWinIn = 0.0f;
        for (float v : winInField_) {
            maxPrevWinIn = std::max(maxPrevWinIn, v);
        }

        bool justSnapshottedOut = false;
        float maxWinDelta = 0.0f;
        if (maxTargetWin <= 0.002f && maxPrevWinIn > 0.002f) {
            // Total window departure: hand off active spatial field cleanly to outgoing rightward wash-out mask.
            for (std::size_t i = 0; i < kTideSampleCount; ++i) {
                winOutMask_[i] = std::max(winOutMask_[i], winInField_[i]);
                winInField_[i] = 0.0f;
            }
            winOutLife_ = 1.0f;
            justSnapshottedOut = true;
            maxWinDelta = maxPrevWinIn;
        } else {
            for (std::size_t i = 0; i < kTideSampleCount; ++i) {
                const float cur = winInField_[i];
                const float tgt = targetWin[i];
                float nextVal = cur;
                if (tgt > cur) {
                    nextVal = std::min(tgt, cur + subDt * pigmentInRate);
                } else if (tgt < cur) {
                    nextVal = std::max(tgt, cur - subDt * pigmentOutRate);
                }
                winInField_[i] = nextVal;
                maxWinDelta = std::max(maxWinDelta, std::abs(nextVal - cur));
            }
        }

        if (winOutLife_ > 0.0f && !justSnapshottedOut) {
            const float outAdvect = (0.14f + flowSpeed * 0.22f) * static_cast<float>(kTideSampleCount) * subDt;
            for (std::size_t i = 0; i < kTideSampleCount; ++i) {
                const float src = static_cast<float>(i) - outAdvect;
                if (src < 0.0f) {
                    winOutNext_[i] = winOutMask_[0] * std::max(0.0f, 1.0f + src);
                } else {
                    const std::size_t i0 = std::min(
                        kTideSampleCount - 1,
                        static_cast<std::size_t>(std::floor(src))
                    );
                    const std::size_t i1 = std::min(kTideSampleCount - 1, i0 + 1);
                    const float frac = Clamp01(src - static_cast<float>(i0));
                    winOutNext_[i] = winOutMask_[i0] * (1.0f - frac) + winOutMask_[i1] * frac;
                }
            }
            winOutMask_ = winOutNext_;
            winOutLife_ = std::max(0.0f, winOutLife_ - subDt * pigmentOutRate * 0.80f);
            if (winOutLife_ <= 0.0f) {
                winOutMask_.fill(0.0f);
            }
        }

        if (isLastSubstep) {
            maxWinTargetLast = maxTargetWin;
            maxWinDeltaLast = maxWinDelta;
            for (std::size_t i = 0; i < kTideSampleCount; ++i) {
                const float nh = tideH_[i];
                const float fullRise = Smoothstep(0.82f, 0.98f, nh);
                const float attachFactor = fullRise *
                    (effectiveMaximized ? 1.0f : snappedFootprintArr[i]);
                const auto byteR = static_cast<std::uint8_t>(std::lround(Clamp01(nh) * 255.0f));
                const auto byteG = static_cast<std::uint8_t>(std::lround(Clamp01(winInField_[i]) * 255.0f));
                const auto byteB = static_cast<std::uint8_t>(std::lround(Clamp01(attachFactor) * 255.0f));
                const auto byteA = static_cast<std::uint8_t>(std::lround(Clamp01(winOutMask_[i]) * 255.0f));
                const std::size_t idx = i * 4;
                outFrame.tideTexBytes[idx + 0] = byteR;
                outFrame.tideTexBytes[idx + 1] = byteG;
                outFrame.tideTexBytes[idx + 2] = byteB;
                outFrame.tideTexBytes[idx + 3] = byteA;
            }
        }
    }

    const float avgH = sumH / static_cast<float>(kTideSampleCount);
    const float avgV = sumAbsV / static_cast<float>(kTideSampleCount);

    float maxWinIn = 0.0f;
    for (float v : winInField_) {
        maxWinIn = std::max(maxWinIn, v);
    }

    const float motionBoost = 1.0f + avgV * 1.45f;
    simTime_ += clampedDt * (flowSpeed * 1.45f) * motionBoost;

    const float targetAttach = effectiveMaximized ? 1.0f : 0.0f;
    const float attachRate = effectiveMaximized ? 4.5f : 9.0f;
    attached_ += (targetAttach - attached_) * std::min(1.0f, clampedDt * attachRate);

    const float targetShore = effectiveShoreline ? 1.0f : 0.0f;
    shorelineSmooth_ += (targetShore - shorelineSmooth_) * std::min(1.0f, clampedDt * 6.0f);
    if (!effectiveShoreline && shorelineSmooth_ < 0.0008f) {
        shorelineSmooth_ = 0.0f;
    }

    outFrame.maxTide = maxH;
    outFrame.avgTide = avgH;
    outFrame.avgVelocity = avgV;
    outFrame.simTime = simTime_;
    outFrame.attached = attached_;
    outFrame.shorelineSmooth = shorelineSmooth_;
    outFrame.mouseX = Clamp01(SanitizeFinite(snapshot.mouseX, 0.5f));
    outFrame.mouseEnergy = 0.0f; // Reserved; fixed to 0.0 in Stage 1
    outFrame.systemUsesLightTheme = snapshot.systemUsesLightTheme;
    outFrame.windowPigmentPresence = maxWinIn;
    outFrame.hasWindowPigmentSource = (maxWinTargetLast > 0.002f) || (maxWinIn > 0.002f);

    const bool hasActiveTarget = effectiveMaximized || hasActiveDip;
    const bool bowWaveActive = (maxBowStrength > 0.01f);
    const bool pigmentFieldMoving = (winOutLife_ > 0.001f) || (maxWinDeltaLast > 0.001f);
    const bool drainingToSleep = !effectiveShoreline && !hasActiveTarget &&
                                 (maxH >= 0.001f || shorelineSmooth_ >= 0.001f || avgV >= 0.001f || pigmentFieldMoving);

    if (snapshot.isSuppressed) {
        outFrame.targetFpsTier = FrameRateTier::Sleep0Fps;
        calmElapsed_ = 0.0f;
    } else if (!effectiveShoreline && !hasActiveTarget &&
               maxH < 0.001f && shorelineSmooth_ < 0.001f && avgV < 0.001f && !pigmentFieldMoving) {
        outFrame.targetFpsTier = FrameRateTier::Sleep0Fps;
        calmElapsed_ = 0.0f;
    } else if (drainingToSleep || avgV > 0.015f || bowWaveActive || pigmentFieldMoving ||
               outFrame.pigmentOutT < 0.999f ||
               std::abs(attached_ - targetAttach) > 0.01f ||
               std::abs(shorelineSmooth_ - targetShore) > 0.01f ||
               (hasActiveTarget && maxH < 0.01f)) {
        outFrame.targetFpsTier = FrameRateTier::Active60Fps;
        calmElapsed_ = 0.0f;
    } else {
        calmElapsed_ += clampedDt;
        outFrame.targetFpsTier = (calmElapsed_ >= 1.0f)
            ? FrameRateTier::Calm30Fps
            : FrameRateTier::Active60Fps;
    }

    return TideStats{
        avgH,
        maxH,
        avgV,
        bowWaveActive,
        maxBowStrength,
        dominantBowDir
    };
}

} // namespace tintide::sim
