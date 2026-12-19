#pragma once

#include "core/config.hpp"
#include "core/types.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace tintide::sim {

class PigmentSim {
public:
    explicit PigmentSim(std::uint32_t seed = 0x5069676Du) noexcept;

    void Reset(std::string_view initialPreset = "white");
    void SetTargetPreset(std::string_view presetName);
    void SetTargetPalette(const WindowPalette& target) noexcept;
    void Step(float dt, const AppConfig& config, RenderFrame& outFrame) noexcept;

    [[nodiscard]] float SwapProgress() const noexcept { return swapT_; }
    [[nodiscard]] float PrevSeed() const noexcept { return prevSeed_; }
    [[nodiscard]] float CurrSeed() const noexcept { return currSeed_; }
    [[nodiscard]] const std::string& CurrentPreset() const noexcept { return currentPreset_; }

private:
    float NextRandomUnit() noexcept;

    std::string currentPreset_ = "white";
    RgbColor prevWin_{0.99f, 0.995f, 1.0f};
    RgbColor prevMid_{0.80f, 0.89f, 0.98f};
    RgbColor nextWin_{0.99f, 0.995f, 1.0f};
    RgbColor nextMid_{0.80f, 0.89f, 0.98f};
    float swapT_ = 1.0f;
    float prevSeed_ = 0.0f;
    float currSeed_ = 0.0f;
    std::uint32_t rngState_ = 0x5069676Du;
};

} // namespace tintide::sim
