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

    void Reset(std::string_view initialPreset = "white", bool initiallyPresent = false);
    void SetTargetPreset(std::string_view presetName);
    void SetTargetPalette(const WindowPalette& target) noexcept;
    void ResetWallpaperPalette(const WallpaperPalette& palette) noexcept;
    void SetTargetWallpaperPalette(const WallpaperPalette& target) noexcept;
    void Step(float dt, const AppConfig& config, RenderFrame& outFrame) noexcept;
    void StepSecondary(
        float dt,
        const AppConfig& config,
        bool dualSplitActive,
        float targetSplitX,
        RenderFrame& outFrame
    ) noexcept;

    [[nodiscard]] static float ComputeWallpaperSmoothingTau(const AppConfig& config) noexcept;

    [[nodiscard]] float SwapProgress() const noexcept { return inProgress_; }
    [[nodiscard]] float InProgress() const noexcept { return inProgress_; }
    [[nodiscard]] float OutProgress() const noexcept { return outProgress_; }
    [[nodiscard]] float OutStartStrength() const noexcept { return outStartStrength_; }
    [[nodiscard]] float PrevSeed() const noexcept { return prevSeed_; }
    [[nodiscard]] float CurrSeed() const noexcept { return currSeed_; }
    [[nodiscard]] const std::string& CurrentPreset() const noexcept { return currentPreset_; }
    [[nodiscard]] const WallpaperPalette& CurrentWallpaper() const noexcept { return currentWallpaper_; }
    [[nodiscard]] const WallpaperPalette& TargetWallpaper() const noexcept { return targetWallpaper_; }
    [[nodiscard]] float DualSplitWeight() const noexcept { return dualSplitWeight_; }
    [[nodiscard]] float SplitBoundaryX() const noexcept { return splitBoundaryX_; }

private:
    float NextRandomUnit() noexcept;
    void AdvanceWindowChannel(float safeDt, float flowSpeed, float laziness, bool presentNow) noexcept;

    std::string currentPreset_ = "white";
    RgbColor prevWin_{0.99f, 0.995f, 1.0f};
    RgbColor prevMid_{0.80f, 0.89f, 0.98f};
    RgbColor nextWin_{0.99f, 0.995f, 1.0f};
    RgbColor nextMid_{0.80f, 0.89f, 0.98f};
    float inProgress_ = 0.0f;
    float outProgress_ = 1.0f;
    float outStartStrength_ = 0.0f;
    bool wasPresent_ = false;
    bool outflowIsExit_ = true;
    float prevSeed_ = 0.0f;
    float currSeed_ = 0.0f;
    WallpaperPalette currentWallpaper_{};
    WallpaperPalette targetWallpaper_{};
    float dualSplitWeight_ = 0.0f;
    float splitBoundaryX_ = 0.5f;
    std::uint32_t rngState_ = 0x5069676Du;
};

} // namespace tintide::sim
