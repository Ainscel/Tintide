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

bool ColorsNearEqual(const RgbColor& a, const RgbColor& b) noexcept {
    return std::abs(a.r - b.r) <= kColorEps &&
           std::abs(a.g - b.g) <= kColorEps &&
           std::abs(a.b - b.b) <= kColorEps;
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
    if (outProgress_ < 0.999f) {
        prevWin_ = LerpColor(prevWin_, nextWin_, w);
        prevMid_ = LerpColor(prevMid_, nextMid_, w);
    } else {
        prevWin_ = nextWin_;
        prevMid_ = nextMid_;
    }

    outStartStrength_ = std::clamp(inProgress_, 0.0f, 1.0f);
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

    if (presentNow && !wasPresent_) {
        // Fresh window pigment arrival: pick a fresh wave phase so re-entering never looks static/rewound.
        if (inProgress_ <= 0.005f) {
            currSeed_ = std::fmod(currSeed_ + 1.37f + NextRandomUnit() * 1.9f, kTwoPi);
        }
    } else if (!presentNow && wasPresent_) {
        // Window left fullscreen/snap/dip: hand off active streams to rapid top-down rightward wash-out.
        if (inProgress_ > 0.005f) {
            prevWin_ = nextWin_;
            prevMid_ = nextMid_;
            prevSeed_ = currSeed_;
            outStartStrength_ = std::clamp(inProgress_, 0.0f, 1.0f);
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

    // Keep render tier active during pigment inflow, swap, or exit wash-out regardless of call order.
    const bool pigmentAnimating = (outProgress_ < 0.999f) || (presentNow && inProgress_ < 0.999f);
    if (pigmentAnimating && outFrame.targetFpsTier != FrameRateTier::Sleep0Fps) {
        outFrame.targetFpsTier = FrameRateTier::Active60Fps;
    }
}

} // namespace tintide::sim
