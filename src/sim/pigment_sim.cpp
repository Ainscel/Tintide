#include "sim/pigment_sim.hpp"

#include <algorithm>
#include <cmath>

namespace tintide::sim {

namespace {

constexpr float kTwoPi = 6.28318530718f;
constexpr float kColorEps = 1e-4f;
constexpr float kPresenceEps = 0.002f;
constexpr float kVisibleEps = 0.005f;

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
    targetPalette_ = ResolvePresetPalette(currentPreset_);
    hasPendingPalette_ = false;
    pendingPalette_ = WindowPalette{};
    for (auto& layer : layers_) {
        layer = PigmentLayerState{};
    }
    layerCount_ = 0;
    wasPresent_ = initiallyPresent;
    lastSeed_ = 0.0f;
    dualSplitWeight_ = 0.0f;
    splitBoundaryX_ = 0.5f;
    dualSplitDive_ = 0.0f;

    if (initiallyPresent) {
        PigmentLayerState settled{};
        settled.winRgb = targetPalette_.winRgb;
        settled.midRgb = targetPalette_.midRgb;
        settled.inProgress = 1.0f;
        settled.outProgress = 0.0f;
        settled.seed = 0.0f;
        settled.mode = PigmentLayerMode::ActiveRise;
        settled.enteredViaSwap = false;
        layers_[0] = settled;
        layerCount_ = 1;
    }
}

float PigmentSim::NextRandomUnit() noexcept {
    std::uint32_t x = rngState_;
    x ^= x << 13u;
    x ^= x >> 17u;
    x ^= x << 5u;
    rngState_ = x;
    return static_cast<float>(x & 0x00FFFFFFu) / static_cast<float>(0x01000000u);
}

float PigmentSim::NextWaveSeed() noexcept {
    lastSeed_ = std::fmod(lastSeed_ + 1.37f + NextRandomUnit() * 1.9f, kTwoPi);
    return lastSeed_;
}

bool PigmentSim::IsActiveMode(PigmentLayerMode mode) const noexcept {
    return mode == PigmentLayerMode::ActiveRise || mode == PigmentLayerMode::ActiveSwap;
}

bool PigmentSim::IsOutgoingMode(PigmentLayerMode mode) const noexcept {
    return mode == PigmentLayerMode::OutSwap || mode == PigmentLayerMode::OutExit;
}

const PigmentLayerState* PigmentSim::FindActiveLayer() const noexcept {
    for (std::size_t i = layerCount_; i > 0; --i) {
        if (IsActiveMode(layers_[i - 1].mode)) {
            return &layers_[i - 1];
        }
    }
    return nullptr;
}

PigmentLayerState* PigmentSim::FindActiveLayer() noexcept {
    for (std::size_t i = layerCount_; i > 0; --i) {
        if (IsActiveMode(layers_[i - 1].mode)) {
            return &layers_[i - 1];
        }
    }
    return nullptr;
}

const PigmentLayerState* PigmentSim::FindNewestOutgoingLayer() const noexcept {
    for (std::size_t i = layerCount_; i > 0; --i) {
        if (IsOutgoingMode(layers_[i - 1].mode)) {
            return &layers_[i - 1];
        }
    }
    return nullptr;
}

bool PigmentSim::PushLayer(const PigmentLayerState& layer) noexcept {
    if (layerCount_ >= kMaxPigmentLayers) {
        return false;
    }
    layers_[layerCount_++] = layer;
    for (std::size_t i = layerCount_; i < kMaxPigmentLayers; ++i) {
        layers_[i] = PigmentLayerState{};
    }
    return true;
}

void PigmentSim::StartSwapLayer(PigmentLayerState& active, const WindowPalette& target) noexcept {
    // C0-continuous handoff:
    // 1. Any already-outgoing earlier layer(s) stay 100% untouched (keep their outProgress, seed, and pure color).
    // 2. Current active layer converts IN-PLACE to OutSwap keeping its exact reached inProgress, seed, enteredViaSwap, and pure color.
    active.mode = PigmentLayerMode::OutSwap;
    active.outProgress = 0.0f;

    // 3. Spawn a fresh ActiveSwap layer from the left (inProgress = 0 -> zero visual pop on the interrupt frame).
    PigmentLayerState incoming{};
    incoming.winRgb = target.winRgb;
    incoming.midRgb = target.midRgb;
    incoming.inProgress = 0.0f;
    incoming.outProgress = 0.0f;
    incoming.seed = NextWaveSeed();
    incoming.mode = PigmentLayerMode::ActiveSwap;
    incoming.enteredViaSwap = true;
    (void)PushLayer(incoming);
}

void PigmentSim::TryDispatchPendingLayer(bool presentNow) noexcept {
    if (!hasPendingPalette_ || !presentNow || layerCount_ >= kMaxPigmentLayers) {
        return;
    }

    PigmentLayerState* active = FindActiveLayer();
    if (active == nullptr) {
        PigmentLayerState arrival{};
        arrival.winRgb = pendingPalette_.winRgb;
        arrival.midRgb = pendingPalette_.midRgb;
        arrival.inProgress = 0.0f;
        arrival.outProgress = 0.0f;
        arrival.seed = NextWaveSeed();
        arrival.mode = PigmentLayerMode::ActiveRise;
        arrival.enteredViaSwap = false;
        if (PushLayer(arrival)) {
            hasPendingPalette_ = false;
        }
        return;
    }

    if (ColorsNearEqual(active->winRgb, pendingPalette_.winRgb) &&
        ColorsNearEqual(active->midRgb, pendingPalette_.midRgb)) {
        hasPendingPalette_ = false;
        return;
    }

    if (active->inProgress <= kVisibleEps) {
        active->winRgb = pendingPalette_.winRgb;
        active->midRgb = pendingPalette_.midRgb;
        hasPendingPalette_ = false;
        return;
    }

    StartSwapLayer(*active, pendingPalette_);
    hasPendingPalette_ = false;
}

void PigmentSim::CompactLayers() noexcept {
    std::size_t writeIdx = 0;
    for (std::size_t i = 0; i < layerCount_; ++i) {
        const auto& l = layers_[i];
        const bool finishedOutgoing = IsOutgoingMode(l.mode) && (l.outProgress >= 1.0f);
        if (l.mode != PigmentLayerMode::Inactive && !finishedOutgoing) {
            if (writeIdx != i) {
                layers_[writeIdx] = l;
            }
            ++writeIdx;
        }
    }
    layerCount_ = writeIdx;
    for (std::size_t i = layerCount_; i < kMaxPigmentLayers; ++i) {
        layers_[i] = PigmentLayerState{};
    }
}

float PigmentSim::InProgress() const noexcept {
    if (const auto* active = FindActiveLayer()) {
        return active->inProgress;
    }
    return 0.0f;
}

float PigmentSim::OutProgress() const noexcept {
    if (const auto* out = FindNewestOutgoingLayer()) {
        return out->outProgress;
    }
    return 1.0f;
}

float PigmentSim::OutStartStrength() const noexcept {
    if (const auto* out = FindNewestOutgoingLayer()) {
        return out->inProgress;
    }
    return 0.0f;
}

float PigmentSim::PrevSeed() const noexcept {
    if (const auto* out = FindNewestOutgoingLayer()) {
        return out->seed;
    }
    return 0.0f;
}

float PigmentSim::CurrSeed() const noexcept {
    if (const auto* active = FindActiveLayer()) {
        return active->seed;
    }
    return lastSeed_;
}

void PigmentSim::SetTargetPalette(const WindowPalette& target) noexcept {
    if (ColorsNearEqual(target.winRgb, targetPalette_.winRgb) &&
        ColorsNearEqual(target.midRgb, targetPalette_.midRgb)) {
        return;
    }

    targetPalette_ = target;

    PigmentLayerState* active = FindActiveLayer();
    // If no window pigment is currently visible on the river, update silently so pure desktop never flashes.
    if (active == nullptr || (!wasPresent_ && active->inProgress <= kVisibleEps)) {
        if (active != nullptr) {
            active->winRgb = target.winRgb;
            active->midRgb = target.midRgb;
        }
        if (hasPendingPalette_) {
            pendingPalette_ = target;
        }
        return;
    }

    // If the active layer has barely started (invisible <= 0.5%), replace its target color in place without spawning an empty ghost.
    if (active->inProgress <= kVisibleEps) {
        active->winRgb = target.winRgb;
        active->midRgb = target.midRgb;
        hasPendingPalette_ = false;
        return;
    }

    // If switching back to the color already flowing in on the active layer, simply cancel any queued pending swap.
    if (ColorsNearEqual(active->winRgb, target.winRgb) &&
        ColorsNearEqual(active->midRgb, target.midRgb)) {
        hasPendingPalette_ = false;
        return;
    }

    if (layerCount_ < kMaxPigmentLayers) {
        hasPendingPalette_ = false;
        StartSwapLayer(*active, target);
    } else {
        // Never force-evict a still-visible outgoing layer: coalesce into pending target and let the oldest tail drain naturally to 1.0.
        hasPendingPalette_ = true;
        pendingPalette_ = target;
    }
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
        // Fresh window pigment arrival (desktop/dip -> active): spawn a clean ActiveRise layer with a fresh wave seed.
        // Any still-draining OutExit layer remains in place and finishes smoothly without snapping.
        if (FindActiveLayer() == nullptr) {
            PigmentLayerState arrival{};
            arrival.winRgb = targetPalette_.winRgb;
            arrival.midRgb = targetPalette_.midRgb;
            arrival.inProgress = 0.0f;
            arrival.outProgress = 0.0f;
            arrival.seed = NextWaveSeed();
            arrival.mode = PigmentLayerMode::ActiveRise;
            arrival.enteredViaSwap = false;
            if (PushLayer(arrival)) {
                hasPendingPalette_ = false;
            } else {
                hasPendingPalette_ = true;
                pendingPalette_ = targetPalette_;
            }
        }
    } else if (!presentNow && wasPresent_) {
        // Window left fullscreen/snap/dip: hand off every live stream cleanly to rapid top-down rightward wash-out.
        hasPendingPalette_ = false;
        for (std::size_t i = 0; i < layerCount_; ++i) {
            auto& l = layers_[i];
            if (IsActiveMode(l.mode)) {
                if (l.inProgress > kVisibleEps) {
                    l.mode = PigmentLayerMode::OutExit;
                    l.outProgress = 0.0f;
                } else {
                    l.mode = PigmentLayerMode::Inactive;
                }
            } else if (l.mode == PigmentLayerMode::OutSwap) {
                // Keep existing outProgress so an already-exiting mid-swap layer never rewinds on exit.
                l.mode = PigmentLayerMode::OutExit;
            }
        }
        CompactLayers();
    }

    // Count concurrent outgoing layers so older trailing tails smoothly clear the queue without ever popping.
    std::size_t outSwapCount = 0;
    std::size_t oldestOutSwapIdx = kMaxPigmentLayers;
    std::size_t oldestOutExitIdx = kMaxPigmentLayers;
    for (std::size_t i = 0; i < layerCount_; ++i) {
        if (layers_[i].mode == PigmentLayerMode::OutSwap) {
            if (oldestOutSwapIdx == kMaxPigmentLayers) {
                oldestOutSwapIdx = i;
            }
            ++outSwapCount;
        } else if (layers_[i].mode == PigmentLayerMode::OutExit) {
            if (oldestOutExitIdx == kMaxPigmentLayers) {
                oldestOutExitIdx = i;
            }
        }
    }

    const float swapRate = 0.34f + flowSpeed * 0.42f;
    const float riseRate = (0.72f + flowSpeed * 0.65f) / laziness;
    const float exitRate = (1.30f + flowSpeed * 0.75f) / laziness;

    std::size_t outSwapOrder = 0;
    for (std::size_t i = 0; i < layerCount_; ++i) {
        auto& l = layers_[i];
        if (l.mode == PigmentLayerMode::ActiveRise) {
            if (presentNow) {
                l.inProgress = std::min(1.0f, l.inProgress + safeDt * riseRate);
            } else {
                l.mode = PigmentLayerMode::Inactive;
            }
        } else if (l.mode == PigmentLayerMode::ActiveSwap) {
            if (presentNow) {
                l.inProgress = std::min(1.0f, l.inProgress + safeDt * swapRate);
            } else {
                l.mode = PigmentLayerMode::Inactive;
            }
        } else if (l.mode == PigmentLayerMode::OutSwap) {
            const std::size_t ageRank = (outSwapCount > 0 && outSwapOrder < outSwapCount)
                ? (outSwapCount - 1 - outSwapOrder)
                : 0;
            ++outSwapOrder;

            float accel = 1.0f;
            if (outSwapCount >= 2 && ageRank >= 1) {
                accel = std::min(3.5f, 1.0f + 0.35f * static_cast<float>(ageRank));
            }
            if (hasPendingPalette_) {
                if (i == oldestOutSwapIdx) {
                    accel = std::max(accel, 4.5f);
                } else if (ageRank >= 1) {
                    accel = std::max(accel, 1.5f);
                }
            }
            l.outProgress = std::min(1.0f, l.outProgress + safeDt * swapRate * accel);
        } else if (l.mode == PigmentLayerMode::OutExit) {
            const float exitAccel = (hasPendingPalette_ && i == oldestOutExitIdx) ? 2.5f : 1.0f;
            l.outProgress = std::min(1.0f, l.outProgress + safeDt * exitRate * exitAccel);
        }
    }

    CompactLayers();
    TryDispatchPendingLayer(presentNow);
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

    outFrame.primaryLayers = layers_;

    const PigmentLayerState* active = FindActiveLayer();
    const PigmentLayerState* newestOut = FindNewestOutgoingLayer();

    if (active != nullptr) {
        outFrame.nextWin = active->winRgb;
        outFrame.nextMid = active->midRgb;
        outFrame.pigmentInT = active->inProgress;
        outFrame.swapT = active->inProgress;
        outFrame.currSeed = active->seed;
    } else {
        outFrame.nextWin = targetPalette_.winRgb;
        outFrame.nextMid = targetPalette_.midRgb;
        outFrame.pigmentInT = 0.0f;
        outFrame.swapT = 0.0f;
        outFrame.currSeed = lastSeed_;
    }

    if (newestOut != nullptr) {
        outFrame.prevWin = newestOut->winRgb;
        outFrame.prevMid = newestOut->midRgb;
        outFrame.pigmentOutT = newestOut->outProgress;
        outFrame.pigmentOutPeak = newestOut->inProgress;
        outFrame.pigmentOutUseLiveMask = (newestOut->mode == PigmentLayerMode::OutSwap);
        outFrame.prevSeed = newestOut->seed;
    } else {
        outFrame.prevWin = outFrame.nextWin;
        outFrame.prevMid = outFrame.nextMid;
        outFrame.pigmentOutT = 1.0f;
        outFrame.pigmentOutPeak = 0.0f;
        outFrame.pigmentOutUseLiveMask = false;
        outFrame.prevSeed = 0.0f;
    }

    // Slow continuous low-pass smoothing for dynamic wallpaper palette (never triggers jarring swaps)
    const float wpTau = ComputeWallpaperSmoothingTau(config);
    const float wpAlpha = (safeDt > 0.0f) ? (1.0f - std::exp(-safeDt / wpTau)) : 0.0f;
    currentWallpaper_.deep = StepSmoothColor(currentWallpaper_.deep, targetWallpaper_.deep, wpAlpha);
    currentWallpaper_.blue = StepSmoothColor(currentWallpaper_.blue, targetWallpaper_.blue, wpAlpha);
    currentWallpaper_.skyMist = StepSmoothColor(currentWallpaper_.skyMist, targetWallpaper_.skyMist, wpAlpha);
    currentWallpaper_.lavender = StepSmoothColor(currentWallpaper_.lavender, targetWallpaper_.lavender, wpAlpha);
    currentWallpaper_.peach = StepSmoothColor(currentWallpaper_.peach, targetWallpaper_.peach, wpAlpha);
    outFrame.wallpaper = currentWallpaper_;

    // Keep render tier active while any outgoing layer is draining, active layer is flowing in, or a swap is queued.
    bool pigmentAnimating = hasPendingPalette_;
    for (std::size_t i = 0; i < layerCount_; ++i) {
        const auto& l = layers_[i];
        if (IsOutgoingMode(l.mode) && l.outProgress < 0.999f) {
            pigmentAnimating = true;
            break;
        }
        if (presentNow && IsActiveMode(l.mode) && l.inProgress < 0.999f) {
            pigmentAnimating = true;
            break;
        }
    }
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

    bool hasLiveOutgoing = false;
    for (std::size_t i = 0; i < layerCount_; ++i) {
        if (IsOutgoingMode(layers_[i].mode) && layers_[i].outProgress < 0.999f && layers_[i].inProgress > 0.002f) {
            hasLiveOutgoing = true;
            break;
        }
    }

    // Keep dual-split shader active while outgoing right-pane streams are still washing out cleanly.
    const bool keepSplitVisible = dualSplitActive || hasLiveOutgoing;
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

    // Exponentially damped inflection glide (independent of hasLiveOutgoing so exit starts flowing
    // back to row 1 immediately alongside right-pane wash-out instead of waiting and snapping):
    // - Enter split (0 -> 1): glides right-to-left from screen right edge to splitBoundaryX,
    //   continuously decelerating as it nears the split boundary to match the rest of the water flow.
    // - Exit  split (1 -> 0): glides left-to-right from splitBoundaryX off the right edge smoothly.
    const float targetDive = dualSplitActive ? 1.0f : 0.0f;
    if (safeDt > 0.0f) {
        const float diveSpeedFactor = (0.72f + flowSpeed) / laziness;
        const float diveTau = (dualSplitActive ? 1.05f : 0.68f) / diveSpeedFactor;
        const float diveAlpha = 1.0f - std::exp(-safeDt / diveTau);
        dualSplitDive_ += (targetDive - dualSplitDive_) * diveAlpha;
        if (std::abs(targetDive - dualSplitDive_) <= 0.003f) {
            dualSplitDive_ = targetDive;
        }
    }

    outFrame.secondaryLayers = layers_;

    const PigmentLayerState* active = FindActiveLayer();
    const PigmentLayerState* newestOut = FindNewestOutgoingLayer();

    if (active != nullptr) {
        outFrame.secNextWin = active->winRgb;
        outFrame.secNextMid = active->midRgb;
        outFrame.secPigmentInT = active->inProgress;
        outFrame.secCurrSeed = active->seed;
    } else {
        outFrame.secNextWin = targetPalette_.winRgb;
        outFrame.secNextMid = targetPalette_.midRgb;
        outFrame.secPigmentInT = 0.0f;
        outFrame.secCurrSeed = lastSeed_;
    }

    if (newestOut != nullptr) {
        outFrame.secPrevWin = newestOut->winRgb;
        outFrame.secPrevMid = newestOut->midRgb;
        outFrame.secPigmentOutT = newestOut->outProgress;
        outFrame.secPigmentOutPeak = newestOut->inProgress;
        outFrame.secPigmentOutUseLiveMask = (newestOut->mode == PigmentLayerMode::OutSwap);
        outFrame.secPrevSeed = newestOut->seed;
    } else {
        outFrame.secPrevWin = outFrame.secNextWin;
        outFrame.secPrevMid = outFrame.secNextMid;
        outFrame.secPigmentOutT = 1.0f;
        outFrame.secPigmentOutPeak = 0.0f;
        outFrame.secPigmentOutUseLiveMask = false;
        outFrame.secPrevSeed = 0.0f;
    }

    outFrame.dualSplitWeight = dualSplitWeight_;
    outFrame.splitBoundaryX = splitBoundaryX_;
    outFrame.dualSplitDive = dualSplitDive_;

    bool secAnimating =
        hasPendingPalette_ ||
        hasLiveOutgoing ||
        (presentNow && active != nullptr && active->inProgress < 0.999f) ||
        (std::abs(dualSplitWeight_ - targetWeight) > 0.002f) ||
        (std::abs(dualSplitDive_ - targetDive) > 0.002f) ||
        (dualSplitActive && std::abs(splitBoundaryX_ - clampedSplitX) > 0.002f);
    if (secAnimating && outFrame.targetFpsTier != FrameRateTier::Sleep0Fps) {
        outFrame.targetFpsTier = FrameRateTier::Active60Fps;
    }
}

} // namespace tintide::sim
