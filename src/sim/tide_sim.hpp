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
    float maxBowStrength = 0.0f;
    float bowDirection = 0.0f; // -1 left, 0 none, +1 right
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
    [[nodiscard]] float SampleWindowPigmentAt(float normalizedX) const noexcept;
    [[nodiscard]] float SampleOutMaskAt(float normalizedX) const noexcept;
    [[nodiscard]] const std::array<float, kTideSampleCount>& HeightField() const noexcept { return tideH_; }
    [[nodiscard]] const std::array<float, kTideSampleCount>& WindowPigmentField() const noexcept { return winInField_; }
    [[nodiscard]] float SwellCenter() const noexcept { return swellCenter_; }
    [[nodiscard]] float DrainCenter() const noexcept { return drainCenter_; }
    [[nodiscard]] float SimTime() const noexcept { return simTime_; }
    [[nodiscard]] float Attached() const noexcept { return attached_; }
    [[nodiscard]] float ShorelineSmooth() const noexcept { return shorelineSmooth_; }

private:
    float NextRandomUnit() noexcept;
    void TriggerDirectionShift(bool goingUp) noexcept;

    std::array<float, kTideSampleCount> tideH_{};
    std::array<float, kTideSampleCount> tideV_{};
    std::array<float, kTideSampleCount> tideNextH_{};
    std::array<float, kTideSampleCount> tideNextV_{};
    std::array<float, kTideSampleCount> winInField_{};
    std::array<float, kTideSampleCount> winOutMask_{};
    std::array<float, kTideSampleCount> winOutNext_{};

    float simTime_ = 0.0f;
    float attached_ = 0.0f;
    float shorelineSmooth_ = 1.0f;
    float swellCenter_ = 0.28f;
    float swellPhase_ = 0.5f;
    float drainCenter_ = 0.70f;
    float drainPhase_ = 2.0f;
    float surgeAge_ = 10.0f;
    float calmElapsed_ = 0.0f;
    float winOutLife_ = 0.0f;
    bool wasMaximized_ = false;
    bool hadActiveDip_ = false;
    std::uint32_t rngState_ = 0x54696E74u;
};

} // namespace tintide::sim
