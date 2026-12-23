#pragma once

#include "core/config.hpp"
#include "core/types.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace tintide::render {

// Strict 16-byte-aligned precomputed per-layer pigment block (7 x 16B = 112 bytes).
// Keeps all frame-invariant mode/progress curves out of the pixel shader and eliminates
// per-pixel 8-layer register arrays on low-CU integrated GPUs.
struct alignas(16) PreparedPigmentLayerCB {
    float winRgb[3];
    float scaleLow;

    float midRgb[3];
    float scaleMid;

    float midUpperRgb[3];
    float scaleMain;

    float scaleSeam;
    float driftX;
    float seed;
    float follow;

    float endLowX;
    float endMidX;
    float endMainX;
    float inProgressCap;

    float seamInEdge0;
    float seamInEdge1;
    float seamOutEdge0;
    float seamOutEdge1;

    float maskMode;             // 0 = localWinIn, 1 = max(localWinIn, tideOutMask), 2 = tideOutMask
    float trayConflictWin;      // Precomputed tray readability conflict for winRgb
    float trayConflictMidUpper; // Precomputed tray readability conflict for midUpperRgb
    float pad;
};

static_assert(sizeof(PreparedPigmentLayerCB) == 112, "PreparedPigmentLayerCB must be exactly 112 bytes");
static_assert(sizeof(PreparedPigmentLayerCB) % 16 == 0, "PreparedPigmentLayerCB must be 16-byte aligned");

// Strict 16-byte-aligned cbuffer contract matching shaders/river.hlsl (123 x 16B = 1968 bytes).
struct alignas(16) RiverConstants {
    float maxTide;
    float time;
    float attached;
    float shoreline;

    float mouseX;
    float mouseE;
    float lightTheme;
    float enableTrayClamp;

    float taskbarWidthLogical;
    float taskbarHeightLogical;
    float dualSplitWeight;
    float splitBoundaryX;

    float diveEase;
    float diveEaseSq;
    float diveX;
    float diveSpanLeft;

    float diveSpanRight;
    float winWidthScale;
    float winAlphaScale;
    float winSeamScale;

    float streamFeatherMul;
    float streamHaloMix;
    float trayFullSpan;
    float trayFadeSpan;

    float wpDeep[3];
    float slopeFlowFollow;

    float wpBlue[3];
    float shorelineMinPx;

    float wpSkyMist[3];
    float shorelineMaxPx;

    float wpLavender[3];
    std::uint32_t primaryLayerCount;

    float wpPeach[3];
    std::uint32_t secondaryLayerCount;

    PreparedPigmentLayerCB primaryLayers[kMaxPigmentLayers];
    PreparedPigmentLayerCB secondaryLayers[kMaxPigmentLayers];
};

static_assert(sizeof(RiverConstants) == 1968, "RiverConstants must be exactly 1968 bytes");
static_assert(sizeof(RiverConstants) % 16 == 0, "RiverConstants must be 16-byte aligned");
static_assert(offsetof(RiverConstants, wpDeep) == 96, "RiverConstants::wpDeep offset mismatch");
static_assert(offsetof(RiverConstants, primaryLayerCount) == 156, "RiverConstants::primaryLayerCount offset mismatch");
static_assert(offsetof(RiverConstants, secondaryLayerCount) == 172, "RiverConstants::secondaryLayerCount offset mismatch");
static_assert(offsetof(RiverConstants, primaryLayers) == 176, "RiverConstants::primaryLayers offset mismatch");
static_assert(offsetof(RiverConstants, secondaryLayers) == 1072, "RiverConstants::secondaryLayers offset mismatch");

namespace detail {

inline float Saturate(float v) noexcept {
    return std::clamp(v, 0.0f, 1.0f);
}

inline float Lerp(float a, float b, float t) noexcept {
    return a + (b - a) * t;
}

inline float SafeSmoothstep(float e0, float e1, float x) noexcept {
    const float hi = std::max(e0 + 1e-4f, e1);
    const float t = Saturate((x - e0) / (hi - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline void CopyRgb(float (&dst)[3], const RgbColor& src) noexcept {
    dst[0] = src.r;
    dst[1] = src.g;
    dst[2] = src.b;
}

inline float EvalTrayPigmentConflict(const float (&rgb)[3], bool lightTheme) noexcept {
    const float luma = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
    if (!lightTheme) {
        return SafeSmoothstep(0.66f, 0.94f, luma);
    }
    return SafeSmoothstep(0.36f, 0.08f, luma);
}

inline bool PreparePigmentLayer(
    const PigmentLayerState& src,
    float activeFollow,
    float riseStartX,
    float swapStartX,
    float seamStartX,
    float seamFeather,
    float weightMul,
    bool alwaysIncludeLiveMaskInOut,
    bool lightTheme,
    PreparedPigmentLayerCB& dst
) noexcept {
    if (src.mode == PigmentLayerMode::Inactive || weightMul <= 0.002f) {
        return false;
    }

    dst = {};
    CopyRgb(dst.winRgb, src.winRgb);
    CopyRgb(dst.midRgb, src.midRgb);
    dst.midUpperRgb[0] = Lerp(src.midRgb.r, src.winRgb.r, 0.52f);
    dst.midUpperRgb[1] = Lerp(src.midRgb.g, src.winRgb.g, 0.52f);
    dst.midUpperRgb[2] = Lerp(src.midRgb.b, src.winRgb.b, 0.52f);

    dst.driftX = 0.0f;
    dst.seed = src.seed;
    dst.follow = activeFollow;
    dst.endLowX = 1.38f;
    dst.endMidX = 1.38f;
    dst.endMainX = 1.38f;

    // Default seam spatial bounds evaluate to 1.0 for all x in [0, 1] without branching.
    dst.seamInEdge0 = 10.0f;
    dst.seamInEdge1 = 11.0f;
    dst.seamOutEdge0 = -11.0f;
    dst.seamOutEdge1 = -10.0f;

    dst.trayConflictWin = EvalTrayPigmentConflict(dst.winRgb, lightTheme);
    dst.trayConflictMidUpper = EvalTrayPigmentConflict(dst.midUpperRgb, lightTheme);

    switch (src.mode) {
        case PigmentLayerMode::ActiveRise: {
            dst.maskMode = 0.0f; // localWinIn
            dst.inProgressCap = src.inProgress;
            dst.scaleLow = weightMul;
            dst.scaleMid = weightMul;
            dst.scaleMain = weightMul;
            dst.scaleSeam = weightMul;

            dst.endLowX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.00f, 0.50f, src.inProgress));
            dst.endMidX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.22f, 0.76f, src.inProgress));
            dst.endMainX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.44f, 0.94f, src.inProgress));
            break;
        }
        case PigmentLayerMode::ActiveSwap: {
            const float inLowF = SafeSmoothstep(0.00f, 0.56f, src.inProgress);
            const float inMidF = SafeSmoothstep(0.06f, 0.64f, src.inProgress);
            const float inMainF = SafeSmoothstep(0.10f, 0.70f, src.inProgress);

            dst.maskMode = 0.0f; // localWinIn
            dst.inProgressCap = 2.0f; // uncapped
            dst.scaleLow = inLowF * weightMul;
            dst.scaleMid = inMidF * weightMul;
            dst.scaleMain = inMainF * weightMul;
            dst.scaleSeam = weightMul;

            const float seamFront = Lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, src.inProgress));
            dst.seamInEdge0 = seamFront - seamFeather;
            dst.seamInEdge1 = seamFront + seamFeather;

            dst.endLowX = Lerp(swapStartX, 1.38f, inLowF);
            dst.endMidX = Lerp(swapStartX, 1.38f, inMidF);
            dst.endMainX = Lerp(swapStartX, 1.38f, inMainF);
            break;
        }
        case PigmentLayerMode::OutSwap: {
            const float outDrift = SafeSmoothstep(0.18f, 1.00f, src.outProgress) * 0.52f;
            const float outLowF = 1.0f - SafeSmoothstep(0.28f, 0.90f, src.outProgress);
            const float outMidF = 1.0f - SafeSmoothstep(0.34f, 0.95f, src.outProgress);
            const float outMainF = 1.0f - SafeSmoothstep(0.38f, 1.00f, src.outProgress);

            const float outBack = Lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, src.outProgress));
            dst.seamOutEdge0 = outBack - seamFeather;
            dst.seamOutEdge1 = outBack + seamFeather;

            dst.maskMode = 1.0f; // max(localWinIn, tideOutMask)
            dst.driftX = outDrift;

            if (src.enteredViaSwap) {
                const float peakLowF = SafeSmoothstep(0.00f, 0.56f, src.inProgress);
                const float peakMidF = SafeSmoothstep(0.06f, 0.64f, src.inProgress);
                const float peakMainF = SafeSmoothstep(0.10f, 0.70f, src.inProgress);

                dst.inProgressCap = 2.0f; // uncapped
                dst.scaleLow = peakLowF * outLowF * weightMul;
                dst.scaleMid = peakMidF * outMidF * weightMul;
                dst.scaleMain = peakMainF * outMainF * weightMul;
                dst.scaleSeam = weightMul;

                const float reachedFront =
                    Lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, src.inProgress)) + outDrift * 1.15f;
                dst.seamInEdge0 = reachedFront - seamFeather;
                dst.seamInEdge1 = reachedFront + seamFeather;

                dst.endLowX = Lerp(swapStartX, 1.38f, peakLowF) + outDrift * 0.18f;
                dst.endMidX = Lerp(swapStartX, 1.38f, peakMidF) + outDrift * 0.18f;
                dst.endMainX = Lerp(swapStartX, 1.38f, peakMainF) + outDrift * 0.18f;
            } else {
                dst.inProgressCap = src.inProgress;
                dst.scaleLow = outLowF * weightMul;
                dst.scaleMid = outMidF * weightMul;
                dst.scaleMain = outMainF * weightMul;
                dst.scaleSeam = weightMul;

                dst.endLowX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.00f, 0.50f, src.inProgress)) + outDrift * 0.18f;
                dst.endMidX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.22f, 0.76f, src.inProgress)) + outDrift * 0.18f;
                dst.endMainX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.44f, 0.94f, src.inProgress)) + outDrift * 0.18f;
            }
            break;
        }
        case PigmentLayerMode::OutExit: {
            const float outDrift = src.outProgress * 0.54f;
            const float fadeLow = 1.0f - SafeSmoothstep(0.24f, 0.96f, src.outProgress);
            const float fadeMid = 1.0f - SafeSmoothstep(0.12f, 0.78f, src.outProgress);
            const float fadeMain = 1.0f - SafeSmoothstep(0.00f, 0.58f, src.outProgress);
            const float fadeSeam = 1.0f - SafeSmoothstep(0.00f, 0.22f, src.outProgress);

            dst.maskMode = alwaysIncludeLiveMaskInOut ? 1.0f : 2.0f;
            dst.driftX = outDrift;
            dst.follow = Lerp(activeFollow, 0.14f, SafeSmoothstep(0.0f, 0.25f, src.outProgress));

            if (src.enteredViaSwap) {
                const float peakLowF = SafeSmoothstep(0.00f, 0.56f, src.inProgress);
                const float peakMidF = SafeSmoothstep(0.06f, 0.64f, src.inProgress);
                const float peakMainF = SafeSmoothstep(0.10f, 0.70f, src.inProgress);

                dst.inProgressCap = 2.0f; // uncapped
                dst.scaleLow = peakLowF * fadeLow * weightMul;
                dst.scaleMid = peakMidF * fadeMid * weightMul;
                dst.scaleMain = peakMainF * fadeMain * weightMul;
                dst.scaleSeam = fadeSeam * weightMul;

                const float reachedFront =
                    Lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, src.inProgress)) + outDrift * 0.50f;
                dst.seamInEdge0 = reachedFront - seamFeather;
                dst.seamInEdge1 = reachedFront + seamFeather;

                dst.endLowX = Lerp(swapStartX, 1.38f, peakLowF) + outDrift * 0.18f;
                dst.endMidX = Lerp(swapStartX, 1.38f, peakMidF) + outDrift * 0.18f;
                dst.endMainX = Lerp(swapStartX, 1.38f, peakMainF) + outDrift * 0.18f;
            } else {
                dst.inProgressCap = src.inProgress;
                dst.scaleLow = fadeLow * weightMul;
                dst.scaleMid = fadeMid * weightMul;
                dst.scaleMain = fadeMain * weightMul;
                dst.scaleSeam = fadeSeam * weightMul;

                dst.endLowX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.00f, 0.50f, src.inProgress)) + outDrift * 0.18f;
                dst.endMidX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.22f, 0.76f, src.inProgress)) + outDrift * 0.18f;
                dst.endMainX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.44f, 0.94f, src.inProgress)) + outDrift * 0.18f;
            }
            break;
        }
        case PigmentLayerMode::Inactive:
        default:
            return false;
    }

    return true;
}

} // namespace detail

inline RiverConstants BuildRiverConstants(
    const RenderFrame& frame,
    const AppConfig& config,
    float logicalWidth,
    float logicalHeight
) noexcept {
    RiverConstants cb{};
    cb.maxTide = frame.maxTide;
    cb.time = frame.simTime;
    cb.attached = frame.attached;
    cb.shoreline = frame.shorelineSmooth;

    cb.mouseX = frame.mouseX;
    cb.mouseE = frame.mouseEnergy;
    cb.lightTheme = frame.systemUsesLightTheme ? 1.0f : 0.0f;
    cb.enableTrayClamp = (config.trayReadabilityMode == "fluid") ? 1.0f : 0.0f;

    const float tbWidth = std::max(320.0f, logicalWidth);
    const float tbHeight = std::max(24.0f, logicalHeight);
    cb.taskbarWidthLogical = tbWidth;
    cb.taskbarHeightLogical = tbHeight;

    const float dw = detail::Saturate(frame.dualSplitWeight);
    const float splitX = std::clamp(frame.splitBoundaryX, 0.15f, 0.85f);
    cb.dualSplitWeight = dw;
    cb.splitBoundaryX = splitX;

    const float diveT = detail::Saturate(frame.dualSplitDive);
    const float expNorm = 1.0f - std::exp(-3.0f);
    const float diveEase = (1.0f - std::exp(-3.0f * diveT)) / expNorm;
    const float diveEaseSq = diveEase * diveEase;
    cb.diveEase = diveEase;
    cb.diveEaseSq = diveEaseSq;
    cb.diveX = detail::Lerp(1.30f, splitX, diveEase);
    cb.diveSpanLeft = detail::Lerp(0.28f, 0.09f, diveEaseSq);
    cb.diveSpanRight = detail::Lerp(0.32f, 0.14f, diveEaseSq);

    const float winScale = std::clamp(static_cast<float>(config.windowColorPercent) / 40.0f, 0.25f, 1.875f);
    cb.winWidthScale = std::pow(winScale, 0.45f);
    cb.winAlphaScale = std::pow(winScale, 0.70f);
    cb.winSeamScale = (winScale < 1.0f)
        ? detail::Lerp(0.50f, 1.0f, detail::Saturate((winScale - 0.25f) / 0.75f))
        : detail::Lerp(1.0f, 1.22f, detail::Saturate((winScale - 1.0f) / 0.875f));

    const float sharp = detail::Saturate(config.streamSharpness);
    cb.streamFeatherMul = (sharp < 0.5f)
        ? detail::Lerp(1.70f, 1.00f, sharp * 2.0f)
        : detail::Lerp(1.00f, 0.38f, (sharp - 0.5f) * 2.0f);
    cb.streamHaloMix = (sharp < 0.5f)
        ? detail::Lerp(0.84f, 0.56f, sharp * 2.0f)
        : detail::Lerp(0.56f, 0.22f, (sharp - 0.5f) * 2.0f);

    constexpr float kTrayFullWidthLogical = 145.0f;
    constexpr float kTrayFadeEndLogical = 245.0f;
    cb.trayFullSpan = std::min(kTrayFullWidthLogical, tbWidth * 0.15f);
    cb.trayFadeSpan = std::max(cb.trayFullSpan + 48.0f, std::min(kTrayFadeEndLogical, tbWidth * 0.25f));

    const float activeFollow = std::clamp(config.slopeFlowFollow, 0.20f, 1.0f);
    const int clampedShoreMin = std::clamp(config.shorelineMinPx, 0, 20);
    const int clampedShoreMax = std::clamp(std::max(clampedShoreMin, config.shorelineMaxPx), 0, 20);
    const float shoreMinPx = std::clamp(static_cast<float>(clampedShoreMin), 0.0f, tbHeight * 0.5f);
    const float shoreMaxPx = std::clamp(
        std::max(shoreMinPx, static_cast<float>(clampedShoreMax)),
        shoreMinPx,
        tbHeight * 0.5f
    );

    detail::CopyRgb(cb.wpDeep, frame.wallpaper.deep);
    cb.slopeFlowFollow = activeFollow;

    detail::CopyRgb(cb.wpBlue, frame.wallpaper.blue);
    cb.shorelineMinPx = shoreMinPx;

    detail::CopyRgb(cb.wpSkyMist, frame.wallpaper.skyMist);
    cb.shorelineMaxPx = shoreMaxPx;

    detail::CopyRgb(cb.wpLavender, frame.wallpaper.lavender);
    detail::CopyRgb(cb.wpPeach, frame.wallpaper.peach);

    std::uint32_t primaryCount = 0;
    for (std::size_t i = 0; i < kMaxPigmentLayers; ++i) {
        PreparedPigmentLayerCB prepared{};
        if (detail::PreparePigmentLayer(
                frame.primaryLayers[i],
                activeFollow,
                0.55f,
                0.32f,
                -0.22f,
                0.22f,
                1.0f,
                false,
                frame.systemUsesLightTheme,
                prepared)) {
            cb.primaryLayers[primaryCount++] = prepared;
        }
    }
    cb.primaryLayerCount = primaryCount;

    std::uint32_t secondaryCount = 0;
    if (dw > 0.002f) {
        const float secRiseStartX = std::min(0.95f, splitX + 0.28f);
        const float secSwapStartX = std::min(0.92f, splitX + 0.22f);
        const float secSeamStartX = splitX - 0.18f;
        for (std::size_t i = 0; i < kMaxPigmentLayers; ++i) {
            PreparedPigmentLayerCB prepared{};
            if (detail::PreparePigmentLayer(
                    frame.secondaryLayers[i],
                    activeFollow,
                    secRiseStartX,
                    secSwapStartX,
                    secSeamStartX,
                    0.18f,
                    dw,
                    true,
                    frame.systemUsesLightTheme,
                    prepared)) {
                cb.secondaryLayers[secondaryCount++] = prepared;
            }
        }
    }
    cb.secondaryLayerCount = secondaryCount;

    return cb;
}

} // namespace tintide::render
