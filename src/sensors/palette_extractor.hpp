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

struct SampleRectI {
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t right = 0;
    std::int32_t bottom = 0;

    [[nodiscard]] std::int32_t Width() const noexcept { return right - left; }
    [[nodiscard]] std::int32_t Height() const noexcept { return bottom - top; }
    [[nodiscard]] bool IsValid() const noexcept { return right > left && bottom > top; }
};

enum class WallpaperSampleMode : std::uint8_t {
    Taskbar = 0, // Taskbar area only (seamless wallpaper-under-taskbar melting)
    Whole = 1,   // Full monitor wallpaper (area-dominant 60-30-10 extraction)
    Focal = 2    // Full monitor wallpaper (OKLCh visual focal / salient color extraction)
};

// Gentle center/rule-of-thirds composition weight for Focal wallpaper sampling:
// normX, normY in [0, 1] across the monitor frame -> ~1.40 at center, ~0.79 at extreme corners.
[[nodiscard]] float ComputeFocalSpatialWeight(float normX, float normY) noexcept;

struct WallpaperRoiPx {
    std::uint32_t left = 0;
    std::uint32_t top = 0;
    std::uint32_t right = 0;
    std::uint32_t bottom = 0;
    std::uint32_t taskbarSplitY = 0;
    bool useSplitWeighting = false;
    bool valid = false;
};

// Maps a monitor's wallpaper sampling region (taskbar-only or full monitor) from virtual desktop coordinates
// into a captured top-level wallpaper root frame (e.g., Progman spanning negative/mixed-DPI coordinates).
[[nodiscard]] WallpaperRoiPx ComputeDynamicWallpaperRoi(
    std::uint32_t frameW,
    std::uint32_t frameH,
    const SampleRectI& captureRootRect,
    const SampleRectI& monitorRect,
    const SampleRectI& taskbarRect,
    WallpaperSampleMode mode
) noexcept;

// Maps a monitor's wallpaper sampling region (taskbar-only or full monitor) into a static wallpaper image,
// honoring single-monitor Fill cropping and multi-monitor Span virtual-desktop cropping.
[[nodiscard]] WallpaperRoiPx ComputeStaticWallpaperCropRoi(
    std::uint32_t imgW,
    std::uint32_t imgH,
    const SampleRectI& monitorRect,
    const SampleRectI& taskbarRect,
    const SampleRectI& virtualDesktopRect,
    bool isFillMode,
    bool isSpanMode,
    WallpaperSampleMode mode
) noexcept;

// Returns true when a dynamic wallpaper child window covers a significant share (>= 50%)
// of the target monitor or its taskbar area (enables mixed dynamic + static multi-monitor setups).
[[nodiscard]] bool DoesWindowCoverMonitorWallpaper(
    const SampleRectI& windowRect,
    const SampleRectI& monitorRect,
    const SampleRectI& taskbarRect
) noexcept;

struct OklabColor {
    float L = 0.0f;
    float a = 0.0f;
    float b = 0.0f;
};

[[nodiscard]] OklabColor SrgbToOklab(const RgbColor& srgb) noexcept;
[[nodiscard]] RgbColor OklabToSrgb(const OklabColor& lab) noexcept;
[[nodiscard]] float OklabDistance(const RgbColor& a, const RgbColor& b) noexcept;
[[nodiscard]] float OklabChroma(const OklabColor& lab) noexcept;

// Extracts a cohesive 5-slot WallpaperPalette:
// - Taskbar / Whole: 60-30-10 area-dominant family rule (filters scattered low-share noise).
// - Focal: OKLCh visual focus scoring (chroma salience + +-15 deg smoothed hue population + area),
//   gracefully falling back to area-dominant extraction for monochrome/low-chroma wallpapers.
[[nodiscard]] WallpaperPalette ExtractWallpaperPalette(
    const std::vector<SamplePixel>& pixels,
    WallpaperSampleMode mode = WallpaperSampleMode::Taskbar
);

enum class WindowSampleMode : std::uint8_t {
    Hybrid = 0,   // winRgb from adjacent bottom border, midRgb from post-border content
    EdgeOnly = 1  // both winRgb & midRgb from adjacent bottom border
};

struct WindowStripRow {
    int distFromBottomPx = 0;         // 0 = bottommost window pixel row, 1 = 1px above bottom, ...
    std::vector<SamplePixel> pixels;  // horizontal samples along this row
};

struct AdaptiveWindowExtractionResult {
    WindowPalette palette{};
    bool detectedDistinctBorder = false;
    int detectedBorderHeightPx = 0;
    int contentStartDistPx = 0;
};

// Extracts a 2-slot WindowPalette:
// - winRgb keeps high fidelity to the dominant bottom-strip / dipped-slice color for seamless edge melting.
// - midRgb uses a significant secondary tone or synthesizes a wallpaper-harmonized bridge tone.
[[nodiscard]] WindowPalette ExtractWindowPalette(
    const std::vector<SamplePixel>& pixels,
    const WallpaperPalette& currentWallpaper
);

// Scales the user-configured logical bottom border skip (0 or 1 DIP) into physical pixels for the
// target monitor's DPI scale (e.g., 1 DIP -> 1px at 100%/125%, 2px at 150%/175%/200%).
[[nodiscard]] inline int ScaleWindowBorderStartPx(int borderStartPx, float dpiScale) noexcept {
    if (borderStartPx <= 0) {
        return 0;
    }
    const float safeScale = (dpiScale > 0.5f) ? dpiScale : 1.0f;
    const int scaled = static_cast<int>(static_cast<float>(borderStartPx) * safeScale + 0.5f);
    if (scaled < 1) {
        return 1;
    }
    return (scaled > 4) ? 4 : scaled;
}

// Row-by-row upward adaptive border-height detector for maximized & snapped windows:
// - Starts at borderStartPx (0 or 1) and scans upward up to maxBorderScanPx (~10px logical).
// - Rows matching the bottom anchor color form the border band; the first sharp jump (or 2 consecutive
//   diverging rows) marks contentStartDistPx.
// - In EdgeOnly mode: extracts strictly from the border band for zero-seam melting.
// - In Hybrid mode: winRgb comes from the border band, midRgb comes from the pure post-border content band.
// - When no color jump occurs within maxBorderScanPx (uniform borderless window), behaves identically in both modes.
[[nodiscard]] AdaptiveWindowExtractionResult ExtractWindowPaletteAdaptive(
    const std::vector<WindowStripRow>& rowsFromBottom,
    const WallpaperPalette& currentWallpaper,
    WindowSampleMode mode,
    int borderStartPx,
    int maxBorderScanPx
);

// Graceful fallback palette when a window cannot be sampled (e.g., elevated UAC window or unreadable frame):
// derives a calm wallpaper-harmonized neutral transition palette rather than leaking an unrelated old window color.
[[nodiscard]] WindowPalette MakeWallpaperFallbackWindowPalette(const WallpaperPalette& currentWallpaper) noexcept;

struct DebounceProfile {
    float crossWindowThreshold = 0.035f;
    float sameWindowThreshold = 0.055f;
    float pendingConsistencyEps = 0.050f;
    int requiredStableSamples = 2;
    int recheckIntervalMs = 350;
    int pendingConfirmIntervalMs = 160;
};

// Maps user-facing debounce level [0..10] -> perceptual thresholds & polling cadence:
// - 0  : zero debounce (1-sample immediate response, minimal threshold)
// - 4  : balanced default (~0.25-0.5s same-window response, rejects <150ms flashes)
// - 10 : heavy debounce (4 consecutive confirmations, high deadzone)
[[nodiscard]] DebounceProfile ResolveDebounceProfile(int level) noexcept;

struct DebounceOutcome {
    bool shouldCommit = false;
    WindowPalette committedPalette{};
    float deltaE = 0.0f;
};

// Dual-threshold OKLab debouncer parameterized by level [0..10]:
// - Cross-HWND or explicit agileCommit (e.g., user actively dragging a dipped small window):
//   commits immediately once perceptual delta >= profile.crossWindowThreshold.
// - Same-HWND steady state: requires perceptual delta >= profile.sameWindowThreshold AND
//   profile.requiredStableSamples consecutive consistent samples.
class WindowPaletteDebouncer {
public:
    static constexpr float kCrossWindowThreshold = 0.035f;
    static constexpr float kSameWindowThreshold = 0.055f;
    static constexpr float kPendingConsistencyEps = 0.050f;
    static constexpr int kSameWindowRequiredStableSamples = 2;

    void Reset() noexcept;
    void SetLevel(int level) noexcept;
    void ForceCommit(std::uint64_t windowId, const WindowPalette& palette) noexcept;

    [[nodiscard]] DebounceOutcome Observe(
        std::uint64_t windowId,
        const WindowPalette& candidate,
        bool agileCommit = false
    ) noexcept;

    [[nodiscard]] int Level() const noexcept { return level_; }
    [[nodiscard]] const DebounceProfile& Profile() const noexcept { return profile_; }
    [[nodiscard]] bool HasCommitted() const noexcept { return hasCommitted_; }
    [[nodiscard]] bool HasPending() const noexcept { return hasPending_; }
    [[nodiscard]] std::uint64_t CommittedWindowId() const noexcept { return committedWindowId_; }
    [[nodiscard]] const WindowPalette& CommittedPalette() const noexcept { return committedPalette_; }

private:
    int level_ = 4;
    DebounceProfile profile_{};

    bool hasCommitted_ = false;
    std::uint64_t committedWindowId_ = 0;
    WindowPalette committedPalette_{};

    bool hasPending_ = false;
    std::uint64_t pendingWindowId_ = 0;
    WindowPalette pendingPalette_{};
    int pendingStableCount_ = 0;
};

} // namespace tintide::sensors
