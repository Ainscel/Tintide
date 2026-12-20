#include "sim/pigment_sim.hpp"

#include <algorithm>
#include <cmath>

namespace tintide::sim {

namespace {

constexpr float kTwoPi = 6.28318530718f;
constexpr float kColorEps = 1e-4f;
constexpr float kPresenceEps = 0.002f;

RgbColor LerpColor(const RgbColor& a, const RgbColor& b, float t) noexcept {
    return RgbColor{
        a.r + (b.r - a.r) * t,
        a.g + (b.g - a.g) * t,
        a.b + (b.b - a.b) * t
    };
}

bool ColorsNearEqual(const RgbColor& a, const RgbColor& b, float eps = kColorEps) noexcept {
    return std::abs(a.r - b.r) <= eps &&
           std::abs(a.g - b.g) <= eps &&
           std::abs(a.b - b.b) <= eps;
}

RgbColor StepSmoothColor(const RgbColor& current, const RgbColor& target, float alpha) noexcept {
    if (ColorsNearEqual(current, target, 5e-4f)) {
        return target;
    }
    return LerpColor(current, target, alpha);
}

} // namespace

PigmentSim::PigmentSim(std::uint32_t seed) noexcept
    : rngState_(seed == 0u ? 0x5069676Du : seed) {
    Reset("white", false);
}

void PigmentSim::Reset(std::string_view initialPreset, bool initiallyPresent) {
    currentPreset_.assign(initialPreset.empty() ? "white" : initialPreset);
    const WindowPalette pal = ResolvePresetPalette(currentPreset_);
    prevWin_ = pal.winRgb;
    prevMid_ = pal.midRgb;
    nextWin_ = pal.winRgb;
    nextMid_ = pal.midRgb;
    inProgress_ = initiallyPresent ? 1.0f : 0.0f;
    outProgress_ = 1.0f;
    outStartStrength_ = 0.0f;
    wasPresent_ = initiallyPresent;
    outflowIsExit_ = true;
    prevSeed_ = 0.0f;
    currSeed_ = 0.0f;
    dualSplitWeight_ = 0.0f;
    splitBoundaryX_ = 0.5f;
}

float PigmentSim::NextRandomUnit() noexcept {
    std::uint32_t x = rngState_;
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    rngState_ = x;
    return static_cast<float>(x & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

void PigmentSim::SetTargetPalette(const WindowPalette& target) noexcept {
    if (ColorsNearEqual(target.winRgb, nextWin_) && ColorsNearEqual(target.midRgb, nextMid_)) {
        return;
    }

    // If no window pigment is currently visible on the river, update silently so pure desktop never flashes.
    if (!wasPresent_ && inProgress_ <= 0.005f) {
        prevWin_ = target.winRgb;
        prevMid_ = target.midRgb;
        nextWin_ = target.winRgb;
        nextMid_ = target.midRgb;
        return;
    }

    const float w = std::clamp(inProgress_, 0.0f, 1.0f);
    const bool midActiveSwap = (!outflowIsExit_ && outProgress_ < 0.999f);
    if (outProgress_ < 0.999f) {
        prevWin_ = LerpColor(prevWin_, nextWin_, w);
        prevMid_ = LerpColor(prevMid_, nextMid_, w);
    } else {
        prevWin_ = nextWin_;
        prevMid_ = nextMid_;
    }

    // Preserve full outgoing envelope during rapid mid-swap re-triggers so upper layers never drop out.
    outStartStrength_ = midActiveSwap
        ? std::clamp(std::max(outStartStrength_, inProgress_), 0.0f, 1.0f)
        : std::clamp(inProgress_, 0.0f, 1.0f);
    nextWin_ = target.winRgb;
    nextMid_ = target.midRgb;

    prevSeed_ = currSeed_;
    currSeed_ = std::fmod(currSeed_ + 1.37f + NextRandomUnit() * 1.9f, kTwoPi);
    inProgress_ = 0.0f;
    outProgress_ = 0.0f;
    outflowIsExit_ = false;
}

void PigmentSim::SetTargetPreset(std::string_view presetName) {
    const std::string_view normalized = presetName.empty() ? "white" : presetName;
    if (normalized == currentPreset_) {
        return;
    }

    SetTargetPalette(ResolvePresetPalette(normalized));
    currentPreset_.assign(normalized);
}

void PigmentSim::ResetWallpaperPalette(const WallpaperPalette& palette) noexcept {
    currentWallpaper_ = palette;
    targetWallpaper_ = palette;
}

void PigmentSim::SetTargetWallpaperPalette(const WallpaperPalette& target) noexcept {
    targetWallpaper_ = target;
}

float PigmentSim::ComputeWallpaperSmoothingTau(const AppConfig& config) noexcept {
    const float flowSpeed = std::isfinite(config.flowSpeed)
        ? std::clamp(config.flowSpeed, 0.1f, 1.0f)
        : 0.28f;
    const float laziness = std::isfinite(config.laziness)
        ? std::clamp(config.laziness, 0.4f, 1.6f)
        : 1.0f;
    const float rawTau = 1.8f * (0.65f + 0.35f * laziness) / (0.80f + 0.70f * flowSpeed);
    return std::clamp(rawTau, 0.9f, 3.5f);
}

void PigmentSim::AdvanceWindowChannel(float safeDt, float flowSpeed, float laziness, bool presentNow) noexcept {
    if (presentNow && !wasPresent_) {
        // Fresh window pigment arrival: pick a fresh wave phase so re-entering never looks static/rewound.
        if (inProgress_ <= 0.005f) {
            currSeed_ = std::fmod(currSeed_ + 1.37f + NextRandomUnit() * 1.9f, kTwoPi);
        }
    } else if (!presentNow && wasPresent_) {
        // Window left fullscreen/snap/dip: hand off active streams to rapid top-down rightward wash-out.
        const bool midActiveSwap = (!outflowIsExit_ && outProgress_ < 0.999f);
        const float exitPeak = midActiveSwap
            ? std::clamp(std::max(outStartStrength_, inProgress_), 0.0f, 1.0f)
            : std::clamp(inProgress_, 0.0f, 1.0f);
        if (exitPeak > 0.005f) {
            if (midActiveSwap) {
                const float w = std::clamp(inProgress_, 0.0f, 1.0f);
                prevWin_ = LerpColor(prevWin_, nextWin_, w);
                prevMid_ = LerpColor(prevMid_, nextMid_, w);
            } else {
                prevWin_ = nextWin_;
                prevMid_ = nextMid_;
            }
            prevSeed_ = currSeed_;
            outStartStrength_ = exitPeak;
            outProgress_ = 0.0f;
            inProgress_ = 0.0f;
            outflowIsExit_ = true;
        }
    }

    if (presentNow) {
        // In-window A->B swap is paced by river flowSpeed; height-gated arrival scales with (1/laziness, flowSpeed).
        const float inRate = (!outflowIsExit_ && outProgress_ < 0.999f)
            ? (0.34f + flowSpeed * 0.42f)
            : ((0.72f + flowSpeed * 0.65f) / laziness);
        inProgress_ = std::min(1.0f, inProgress_ + safeDt * inRate);
    } else {
        inProgress_ = 0.0f;
    }

    if (outProgress_ < 1.0f) {
        // Exit wash-out scales strictly with drain speed (1/laziness) + flowSpeed so pigment clears in ~35-45% of drain time.
        const float outRate = outflowIsExit_
            ? ((1.30f + flowSpeed * 0.75f) / laziness)
            : (0.34f + flowSpeed * 0.42f);
        outProgress_ = std::min(1.0f, outProgress_ + safeDt * outRate);
        if (outProgress_ >= 1.0f) {
            outStartStrength_ = 0.0f;
        }
    }

    wasPresent_ = presentNow;
}

void PigmentSim::Step(float dt, const AppConfig& config, RenderFrame& outFrame) noexcept {
    const float safeDt = std::isfinite(dt) ? std::clamp(dt, 0.0f, 0.05f) : 0.0f;
    const float flowSpeed = std::isfinite(config.flowSpeed)
        ? std::clamp(config.flowSpeed, 0.1f, 1.0f)
        : 0.28f;
    const float laziness = std::isfinite(config.laziness)
        ? std::clamp(config.laziness, 0.4f, 1.6f)
        : 1.0f;

    const bool presentNow = outFrame.hasWindowPigmentSource &&
                            (outFrame.windowPigmentPresence > kPresenceEps);

    AdvanceWindowChannel(safeDt, flowSpeed, laziness, presentNow);

    outFrame.prevWin = prevWin_;
    outFrame.prevMid = prevMid_;
    outFrame.nextWin = nextWin_;
    outFrame.nextMid = nextMid_;
    outFrame.pigmentInT = inProgress_;
    outFrame.swapT = inProgress_;
    outFrame.pigmentOutT = outProgress_;
    outFrame.pigmentOutPeak = outStartStrength_;
    outFrame.pigmentOutUseLiveMask = !outflowIsExit_;
    outFrame.prevSeed = prevSeed_;
    outFrame.currSeed = currSeed_;

    // Slow continuous low-pass smoothing for dynamic wallpaper palette (never triggers jarring swaps)
    const float wpTau = ComputeWallpaperSmoothingTau(config);
    const float wpAlpha = (safeDt > 0.0f) ? (1.0f - std::exp(-safeDt / wpTau)) : 0.0f;
    currentWallpaper_.deep = StepSmoothColor(currentWallpaper_.deep, targetWallpaper_.deep, wpAlpha);
    currentWallpaper_.blue = StepSmoothColor(currentWallpaper_.blue, targetWallpaper_.blue, wpAlpha);
    currentWallpaper_.skyMist = StepSmoothColor(currentWallpaper_.skyMist, targetWallpaper_.skyMist, wpAlpha);
    currentWallpaper_.lavender = StepSmoothColor(currentWallpaper_.lavender, targetWallpaper_.lavender, wpAlpha);
    currentWallpaper_.peach = StepSmoothColor(currentWallpaper_.peach, targetWallpaper_.peach, wpAlpha);
    outFrame.wallpaper = currentWallpaper_;

    // Keep render tier active during pigment inflow, swap, or exit wash-out regardless of call order.
    const bool pigmentAnimating = (outProgress_ < 0.999f) || (presentNow && inProgress_ < 0.999f);
    if (pigmentAnimating && outFrame.targetFpsTier != FrameRateTier::Sleep0Fps) {
        outFrame.targetFpsTier = FrameRateTier::Active60Fps;
    }
}

void PigmentSim::StepSecondary(
    float dt,
    const AppConfig& config,
    bool dualSplitActive,
    float targetSplitX,
    RenderFrame& outFrame
) noexcept {
    const float safeDt = std::isfinite(dt) ? std::clamp(dt, 0.0f, 0.05f) : 0.0f;
    const float flowSpeed = std::isfinite(config.flowSpeed)
        ? std::clamp(config.flowSpeed, 0.1f, 1.0f)
        : 0.28f;
    const float laziness = std::isfinite(config.laziness)
        ? std::clamp(config.laziness, 0.4f, 1.6f)
        : 1.0f;
    const float clampedSplitX = std::isfinite(targetSplitX)
        ? std::clamp(targetSplitX, 0.15f, 0.85f)
        : 0.5f;

    const bool presentNow = dualSplitActive &&
                            outFrame.hasWindowPigmentSource &&
                            (outFrame.windowPigmentPresence > kPresenceEps);

    AdvanceWindowChannel(safeDt, flowSpeed, laziness, presentNow);

    // Keep dual-split shader active while outgoing right-pane streams are still washing out cleanly.
    const bool keepSplitVisible = dualSplitActive || (outProgress_ < 0.999f && outStartStrength_ > 0.002f);
    if (dualSplitActive) {
        if (dualSplitWeight_ <= 0.001f) {
            splitBoundaryX_ = clampedSplitX;
        } else if (safeDt > 0.0f) {
            const float splitAlpha = 1.0f - std::exp(-safeDt / 0.08f);
            splitBoundaryX_ += (clampedSplitX - splitBoundaryX_) * splitAlpha;
            if (std::abs(clampedSplitX - splitBoundaryX_) < 5e-4f) {
                splitBoundaryX_ = clampedSplitX;
            }
        }
    }

    const float targetWeight = keepSplitVisible ? 1.0f : 0.0f;
    const float weightRate = keepSplitVisible ? (5.2f / laziness) : (4.8f / laziness);
    if (targetWeight > dualSplitWeight_) {
        dualSplitWeight_ = std::min(1.0f, dualSplitWeight_ + safeDt * weightRate);
    } else if (targetWeight < dualSplitWeight_) {
        dualSplitWeight_ = std::max(0.0f, dualSplitWeight_ - safeDt * weightRate);
    }

    outFrame.secPrevWin = prevWin_;
    outFrame.secPrevMid = prevMid_;
    outFrame.secNextWin = nextWin_;
    outFrame.secNextMid = nextMid_;
    outFrame.secPigmentInT = inProgress_;
    outFrame.secPigmentOutT = outProgress_;
    outFrame.secPigmentOutPeak = outStartStrength_;
    outFrame.secPigmentOutUseLiveMask = !outflowIsExit_;
    outFrame.secPrevSeed = prevSeed_;
    outFrame.secCurrSeed = currSeed_;
    outFrame.dualSplitWeight = dualSplitWeight_;
    outFrame.splitBoundaryX = splitBoundaryX_;

    const bool secAnimating =
        (outProgress_ < 0.999f) ||
        (presentNow && inProgress_ < 0.999f) ||
        (std::abs(dualSplitWeight_ - targetWeight) > 0.002f) ||
        (dualSplitActive && std::abs(splitBoundaryX_ - clampedSplitX) > 0.002f);
    if (secAnimating && outFrame.targetFpsTier != FrameRateTier::Sleep0Fps) {
        outFrame.targetFpsTier = FrameRateTier::Active60Fps;
    }
}

} // namespace tintide::sim
