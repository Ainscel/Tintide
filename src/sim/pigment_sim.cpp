#include "sim/pigment_sim.hpp"

#include <algorithm>
#include <cmath>

namespace tintide::sim {

namespace {

RgbColor LerpColor(const RgbColor& a, const RgbColor& b, float t) noexcept {
    return RgbColor{
        a.r + (b.r - a.r) * t,
        a.g + (b.g - a.g) * t,
        a.b + (b.b - a.b) * t
    };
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

void PigmentSim::SetTargetPreset(std::string_view presetName) {
    const std::string_view normalized = presetName.empty() ? "white" : presetName;
    if (normalized == currentPreset_) {
        return;
    }

    const float w = std::clamp(swapT_, 0.0f, 1.0f);
    prevWin_ = LerpColor(prevWin_, nextWin_, w);
    prevMid_ = LerpColor(prevMid_, nextMid_, w);

    const WindowPalette target = ResolvePresetPalette(normalized);
    nextWin_ = target.winRgb;
    nextMid_ = target.midRgb;

    prevSeed_ = currSeed_;
    currSeed_ = std::fmod(currSeed_ + 1.37f + NextRandomUnit() * 1.9f, 6.2831853f);
    swapT_ = 0.0f;
    currentPreset_.assign(normalized);
}

void PigmentSim::Step(float dt, const AppConfig& config, RenderFrame& outFrame) noexcept {
    const float clampedDt = std::clamp(dt, 0.0f, 0.05f);
    const float flowSpeed = std::clamp(config.flowSpeed, 0.1f, 1.0f);

    if (swapT_ < 1.0f) {
        const float swapRate = 0.34f + flowSpeed * 0.42f;
        swapT_ = std::min(1.0f, swapT_ + clampedDt * swapRate);
    }

    outFrame.prevWin = prevWin_;
    outFrame.prevMid = prevMid_;
    outFrame.nextWin = nextWin_;
    outFrame.nextMid = nextMid_;
    outFrame.swapT = swapT_;
    outFrame.prevSeed = prevSeed_;
    outFrame.currSeed = currSeed_;
}

} // namespace tintide::sim
