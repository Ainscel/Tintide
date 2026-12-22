#pragma once

#include "core/config.hpp"
#include "core/types.hpp"

#include <array>
#include <cstddef>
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

    [[nodiscard]] float SwapProgress() const noexcept { return InProgress(); }
    [[nodiscard]] float InProgress() const noexcept;
    [[nodiscard]] float OutProgress() const noexcept;
    [[nodiscard]] float OutStartStrength() const noexcept;
    [[nodiscard]] float PrevSeed() const noexcept;
    [[nodiscard]] float CurrSeed() const noexcept;
    [[nodiscard]] const std::array<PigmentLayerState, kMaxPigmentLayers>& Layers() const noexcept { return layers_; }
    [[nodiscard]] std::size_t ActiveLayerCount() const noexcept { return layerCount_; }
    [[nodiscard]] bool HasPendingPalette() const noexcept { return hasPendingPalette_; }
    [[nodiscard]] const std::string& CurrentPreset() const noexcept { return currentPreset_; }
    [[nodiscard]] const WallpaperPalette& CurrentWallpaper() const noexcept { return currentWallpaper_; }
    [[nodiscard]] const WallpaperPalette& TargetWallpaper() const noexcept { return targetWallpaper_; }
    [[nodiscard]] float DualSplitWeight() const noexcept { return dualSplitWeight_; }
    [[nodiscard]] float SplitBoundaryX() const noexcept { return splitBoundaryX_; }
    [[nodiscard]] float DualSplitDive() const noexcept { return dualSplitDive_; }

private:
    float NextRandomUnit() noexcept;
    float NextWaveSeed() noexcept;
    [[nodiscard]] bool IsActiveMode(PigmentLayerMode mode) const noexcept;
    [[nodiscard]] bool IsOutgoingMode(PigmentLayerMode mode) const noexcept;
    [[nodiscard]] const PigmentLayerState* FindActiveLayer() const noexcept;
    [[nodiscard]] PigmentLayerState* FindActiveLayer() noexcept;
    [[nodiscard]] const PigmentLayerState* FindNewestOutgoingLayer() const noexcept;
    bool PushLayer(const PigmentLayerState& layer) noexcept;
    void StartSwapLayer(PigmentLayerState& active, const WindowPalette& target) noexcept;
    void TryDispatchPendingLayer(bool presentNow) noexcept;
    void CompactLayers() noexcept;
    void AdvanceWindowChannel(float safeDt, float flowSpeed, float laziness, bool presentNow) noexcept;

    std::string currentPreset_ = "white";
    WindowPalette targetPalette_{};
    bool hasPendingPalette_ = false;
    WindowPalette pendingPalette_{};
    std::array<PigmentLayerState, kMaxPigmentLayers> layers_{};
    std::size_t layerCount_ = 0;
    bool wasPresent_ = false;
    float lastSeed_ = 0.0f;
    WallpaperPalette currentWallpaper_{};
    WallpaperPalette targetWallpaper_{};
    float dualSplitWeight_ = 0.0f;
    float splitBoundaryX_ = 0.5f;
    float dualSplitDive_ = 0.0f;
    std::uint32_t rngState_ = 0x5069676Du;
};

} // namespace tintide::sim
