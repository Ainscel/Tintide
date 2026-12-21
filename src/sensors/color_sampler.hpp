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

namespace tintide::sensors {

struct ColorSamplerRequest {
    bool liveEnabled = true;
    bool isSleeping = false;
    bool sampleAboveTaskbar = true;
    WindowSampleMode windowSampleMode = WindowSampleMode::Hybrid;
    int windowBorderStartPx = 1;
    int colorDebounceLevel = 4;
    TaskbarGeometry taskbarGeom{};
    PigmentTargetWindow primaryWindow{};
    PigmentTargetWindow secondaryWindow{}; // Non-zero only in Win11 side-by-side dual split-screen
};

struct LiveColorUpdate {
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

// Dedicated MTA background color sampler:
// - Static wallpaper: direct IDesktopWallpaper + WIC decode with caching (0 ongoing GPU cost, zero desktop icons).
// - Dynamic wallpaper (e.g. Wallpaper Engine on Build 26300): ~1 Hz single-shot borderless WGC capture on top-level
//   ancestor (Progman / WorkerW) weighted 70-75% inside taskbar + optional 0.65xH above-taskbar band.
// - Active window: event-triggered + ~1 Hz single-shot borderless WGC capture (bottom strip for maximized/snapped;
//   windowRect ∩ taskbarRect slice for dipped small windows), protected by OKLab dual-threshold debouncing.
// - Zero CPU/GPU usage when sleeping (Sleep0Fps / suppressed / user-paused / preset mode).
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

private:
    void WorkerMain(std::stop_token stopToken);

    mutable std::mutex mutex_;
    ColorSamplerRequest request_{};
    bool forceImmediateWindow_ = false;
    bool agileWindowCommit_ = false;
    bool forceImmediateSecondary_ = false;
    bool agileSecondaryCommit_ = false;
    bool forceImmediateWallpaper_ = false;
    bool staticWallpaperDirty_ = true;
    bool topologyResetRequested_ = false;
    std::uint64_t requestGen_ = 0;

    UpdateCallback onUpdate_;
    UniqueHandle wakeEvent_;
    std::jthread worker_;
    std::atomic<bool> started_{false};
};

} // namespace tintide::sensors
