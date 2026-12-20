#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <vector>

namespace tintide::sensors {

// Pure C++20 perceptual color extraction & anti-flicker debounce (ZERO Windows/DX/WinRT headers).

struct SamplePixel {
    float r = 0.0f;      // sRGB [0, 1]
    float g = 0.0f;      // sRGB [0, 1]
    float b = 0.0f;      // sRGB [0, 1]
    float weight = 1.0f; // Spatial importance weight (e.g., taskbar-inside > above-taskbar)
};

struct OklabColor {
    float L = 0.0f;
    float a = 0.0f;
    float b = 0.0f;
};

[[nodiscard]] OklabColor SrgbToOklab(const RgbColor& srgb) noexcept;
[[nodiscard]] RgbColor OklabToSrgb(const OklabColor& lab) noexcept;
[[nodiscard]] float OklabDistance(const RgbColor& a, const RgbColor& b) noexcept;
[[nodiscard]] float OklabChroma(const OklabColor& lab) noexcept;

// Extracts a cohesive 5-slot WallpaperPalette following the 60-30-10 dominant-family rule:
// - Extracts at most 1..3 significant area-weighted clusters (filtering scattered low-share noise).
// - Dominant cluster C1 anchors deep/blue/skyMist (with synthesized gradient for monochrome walls).
// - Secondary cluster C2 (>= 15% share) populates lavender; otherwise analogous derivation from C1.
// - Accent cluster C3 (>= 10% share) populates peach; otherwise highlight derivation from C2/C1.
[[nodiscard]] WallpaperPalette ExtractWallpaperPalette(const std::vector<SamplePixel>& pixels);

// Extracts a 2-slot WindowPalette:
// - winRgb keeps high fidelity to the dominant bottom-strip / dipped-slice color for seamless edge melting.
// - midRgb uses a significant secondary tone or synthesizes a wallpaper-harmonized bridge tone.
[[nodiscard]] WindowPalette ExtractWindowPalette(
    const std::vector<SamplePixel>& pixels,
    const WallpaperPalette& currentWallpaper
);

// Graceful fallback palette when a window cannot be sampled (e.g., elevated UAC window or unreadable frame):
// derives a calm wallpaper-harmonized neutral transition palette rather than leaking an unrelated old window color.
[[nodiscard]] WindowPalette MakeWallpaperFallbackWindowPalette(const WallpaperPalette& currentWallpaper) noexcept;

struct DebounceOutcome {
    bool shouldCommit = false;
    WindowPalette committedPalette{};
    float deltaE = 0.0f;
};

// Dual-threshold OKLab debouncer:
// - Cross-HWND or explicit agileCommit (e.g., user actively dragging a dipped small window):
//   commits immediately once perceptual delta >= kCrossWindowThreshold.
// - Same-HWND steady state: requires perceptual delta >= kSameWindowThreshold AND >= 2 consecutive
//   consistent samples (confirmed quickly ~160ms later) so brief flashes/scroll blips never flicker.
class WindowPaletteDebouncer {
public:
    static constexpr float kCrossWindowThreshold = 0.035f;
    static constexpr float kSameWindowThreshold = 0.055f;
    static constexpr float kPendingConsistencyEps = 0.050f;
    static constexpr int kSameWindowRequiredStableSamples = 2;

    void Reset() noexcept;
    void ForceCommit(std::uint64_t windowId, const WindowPalette& palette) noexcept;

    [[nodiscard]] DebounceOutcome Observe(
        std::uint64_t windowId,
        const WindowPalette& candidate,
        bool agileCommit = false
    ) noexcept;

    [[nodiscard]] bool HasCommitted() const noexcept { return hasCommitted_; }
    [[nodiscard]] bool HasPending() const noexcept { return hasPending_; }
    [[nodiscard]] std::uint64_t CommittedWindowId() const noexcept { return committedWindowId_; }
    [[nodiscard]] const WindowPalette& CommittedPalette() const noexcept { return committedPalette_; }

private:
    bool hasCommitted_ = false;
    std::uint64_t committedWindowId_ = 0;
    WindowPalette committedPalette_{};

    bool hasPending_ = false;
    std::uint64_t pendingWindowId_ = 0;
    WindowPalette pendingPalette_{};
    int pendingStableCount_ = 0;
};

} // namespace tintide::sensors
