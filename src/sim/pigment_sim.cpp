#include "sim/pigment_sim.hpp"

#include <algorithm>
#include <cmath>

namespace tintide::sim {

namespace {

constexpr float kTwoPi = 6.28318530718f;
constexpr float kColorEps = 1e-4f;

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
    Reset("white");
}

void PigmentSim::Reset(std::string_view initialPreset) {
    currentPreset_.assign(initialPreset.empty() ? "white" : initialPreset);
    const WindowPalette pal = ResolvePresetPalette(currentPreset_);
    prevWin_ = pal.winRgb;
    prevMid_ = pal.midRgb;
    nextWin_ = pal.winRgb;
    nextMid_ = pal.midRgb;
    swapT_ = 1.0f;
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

    const float w = std::clamp(swapT_, 0.0f, 1.0f);
    prevWin_ = LerpColor(prevWin_, nextWin_, w);
    prevMid_ = LerpColor(prevMid_, nextMid_, w);

    nextWin_ = target.winRgb;
    nextMid_ = target.midRgb;

    prevSeed_ = currSeed_;
    currSeed_ = std::fmod(currSeed_ + 1.37f + NextRandomUnit() * 1.9f, kTwoPi);
    swapT_ = 0.0f;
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

    if (swapT_ < 1.0f) {
        const float swapRate = 0.34f + flowSpeed * 0.42f;
        swapT_ = std::min(1.0f, swapT_ + safeDt * swapRate);
    }

    outFrame.prevWin = prevWin_;
    outFrame.prevMid = prevMid_;
    outFrame.nextWin = nextWin_;
    outFrame.nextMid = nextMid_;
    outFrame.swapT = swapT_;
    outFrame.prevSeed = prevSeed_;
    outFrame.currSeed = currSeed_;

    // Keep render tier active during color-shedding swap regardless of TideSim/PigmentSim call order.
    if (swapT_ < 0.999f && outFrame.targetFpsTier != FrameRateTier::Sleep0Fps) {
        outFrame.targetFpsTier = FrameRateTier::Active60Fps;
    }
}

} // namespace tintide::sim
