#pragma once

#include "core/raii.hpp"
#include "core/types.hpp"
#include "sensors/palette_extractor.hpp"
#include "sensors/window_classifier.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace tintide::sensors {

struct ScreenColorSamplerRequest {
    std::uint64_t taskbarKey = 0;
    bool isPrimary = false;
    bool isSuppressed = false;
    TaskbarGeometry taskbarGeom{};
    PigmentTargetWindow primaryWindow{};
    PigmentTargetWindow secondaryWindow{}; // Non-zero only in Win11 side-by-side dual split-screen
};

struct ColorSamplerRequest {
    bool liveEnabled = true;
    bool isSleeping = false; // Global sleep (user paused, lock screen, display off, suspend)
    WallpaperSampleMode wallpaperSampleMode = WallpaperSampleMode::Taskbar;
    WindowSampleMode windowSampleMode = WindowSampleMode::Hybrid;
    int windowBorderStartPx = 1;
    int colorDebounceLevel = 4;
    std::vector<ScreenColorSamplerRequest> screens;
};

struct ScreenLiveColorUpdate {
    std::uint64_t taskbarKey = 0;
    bool hasWallpaperPalette = false;
    WallpaperPalette wallpaperPalette{};
    bool hasWindowPalette = false;
    WindowPalette windowPalette{};
    bool hasSecondaryWindowPalette = false;
    WindowPalette secondaryWindowPalette{};
    bool wallpaperChanged = false;
    bool windowChanged = false;
    bool secondaryWindowChanged = false;
};

struct LiveColorUpdate {
    std::vector<ScreenLiveColorUpdate> screens;
};

// Dedicated MTA background multi-monitor color sampler:
// - Static wallpaper: direct IDesktopWallpaper (per-monitor path + Span support) + WIC decode with per-screen
//   caching (0 ongoing GPU cost, zero desktop icons).
// - Dynamic wallpaper (e.g. Wallpaper Engine on Build 26300): per-screen coverage detection + shared single-frame
//   borderless WGC capture per unique top-level root (Progman / WorkerW) at ~1 Hz, cropped per monitor ROI.
// - Active window: per-screen PrintWindow(PW_RENDERFULLCONTENT) primary + persistent WGC fallback, each with its
//   own OKLab dual-threshold debouncer.
// - Zero CPU/GPU usage when sleeping (all screens suppressed / global sleep / user-paused / preset mode).
class ColorSampler {
public:
    using UpdateCallback = std::function<void(const LiveColorUpdate&)>;

    ColorSampler() = default;
    ~ColorSampler();

    ColorSampler(const ColorSampler&) = delete;
    ColorSampler& operator=(const ColorSampler&) = delete;

    bool Start(UpdateCallback callback);
    void Stop();

    void UpdateRequest(
        const ColorSamplerRequest& request,
        bool forceImmediateWindow = false,
        bool forceImmediateWallpaper = false
    );

    void NotifyStaticWallpaperChanged();
    void NotifyDisplayTopologyChanged();
    void NotifyVirtualDesktopChanged();

private:
    struct PendingScreenFlags {
        bool forceImmediateWindow = false;
        bool agileWindowCommit = false;
        bool forceImmediateSecondary = false;
        bool agileSecondaryCommit = false;
        bool forceImmediateWallpaper = false;
    };

    void WorkerMain(std::stop_token stopToken);

    mutable std::mutex mutex_;
    ColorSamplerRequest request_{};
    std::unordered_map<std::uint64_t, PendingScreenFlags> pendingByScreen_;
    bool forceImmediateAllWindows_ = false;
    bool forceImmediateAllWallpapers_ = false;
    bool staticWallpaperDirty_ = true;
    bool topologyResetRequested_ = false;
    bool virtualDesktopChangedRequested_ = false;
    std::uint64_t requestGen_ = 0;

    UpdateCallback onUpdate_;
    UniqueHandle wakeEvent_;
    std::jthread worker_;
    std::atomic<bool> started_{false};
};

} // namespace tintide::sensors
