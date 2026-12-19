#pragma once

#include "core/config.hpp"
#include "core/types.hpp"

#include <array>
#include <cstdint>

namespace tintide::sim {

struct TideStats {
    float avgTide = 0.0f;
    float maxTide = 0.0f;
    float avgVelocity = 0.0f;
    bool bowWaveActive = false;
};

class TideSim {
public:
    explicit TideSim(std::uint32_t seed = 0x54696E74u) noexcept;

    void Reset() noexcept;
    TideStats Step(
        float dt,
        const DesktopSnapshot& snapshot,
        const AppConfig& config,
        RenderFrame& outFrame
    ) noexcept;

    [[nodiscard]] float SampleTideAt(float normalizedX) const noexcept;
    [[nodiscard]] float SwellCenter() const noexcept { return swellCenter_; }
    [[nodiscard]] float DrainCenter() const noexcept { return drainCenter_; }

private:
    float NextRandomUnit() noexcept;

    std::array<float, kTideSampleCount> tideH_{};
    std::array<float, kTideSampleCount> tideV_{};
    std::array<float, kTideSampleCount> tideNextH_{};
    std::array<float, kTideSampleCount> tideNextV_{};

    float simTime_ = 0.0f;
    float attached_ = 0.0f;
    float shorelineSmooth_ = 1.0f;
    float swellCenter_ = 0.28f;
    float swellPhase_ = 0.5f;
    float drainCenter_ = 0.70f;
    float drainPhase_ = 2.0f;
    float surgeAge_ = 10.0f;
    float calmElapsed_ = 0.0f;
    bool wasMaximized_ = false;
    std::uint32_t rngState_ = 0x54696E74u;
};

} // namespace tintide::sim
