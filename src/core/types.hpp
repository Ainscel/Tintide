#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace tintide {

inline constexpr std::size_t kTideSampleCount = 64;
inline constexpr std::size_t kMaxPigmentLayers = 8;

struct RgbColor {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
};

enum class PigmentLayerMode : std::uint8_t {
    Inactive = 0,
    ActiveRise = 1, // Entering from desktop rise or dipped small window
    ActiveSwap = 2, // Entering via live A->B window color swap
    OutSwap = 3,    // Outgoing during live A->B window swap (uses max(G, A) spatial mask)
    OutExit = 4     // Outgoing upon leaving fullscreen/snap/dip (uses A spatial mask, decouples from falling tide)
};

struct PigmentLayerState {
    RgbColor winRgb{0.99f, 0.995f, 1.0f};
    RgbColor midRgb{0.80f, 0.89f, 0.98f};
    float inProgress = 0.0f;      // [0, 1] Active: live inflow progress; Outgoing: frozen reached inflow progress
    float outProgress = 0.0f;     // [0, 1] Active: 0.0; Outgoing: rightward wash-out progress (1.0 = cleared)
    float seed = 0.0f;            // Immutable wave phase seed for this layer's lifetime
    PigmentLayerMode mode = PigmentLayerMode::Inactive;
    bool enteredViaSwap = false;  // Preserves exact C0 curve continuity across Active -> Outgoing handoff
};

struct WindowPalette {
    RgbColor winRgb{0.99f, 0.995f, 1.0f};
    RgbColor midRgb{0.80f, 0.89f, 0.98f};
};

struct WallpaperPalette {
    RgbColor deep{0.20f, 0.36f, 0.56f};
    RgbColor blue{0.29f, 0.50f, 0.73f};
    RgbColor skyMist{0.50f, 0.70f, 0.87f};
    RgbColor lavender{0.49f, 0.53f, 0.72f};
    RgbColor peach{0.87f, 0.72f, 0.68f};
};

inline WindowPalette ResolvePresetPalette(std::string_view presetName) noexcept {
    if (presetName == "warm") {
        return WindowPalette{
            RgbColor{0.99f, 0.93f, 0.84f},
            RgbColor{0.95f, 0.78f, 0.64f}
        };
    }
    if (presetName == "dark") {
        return WindowPalette{
            RgbColor{0.10f, 0.14f, 0.23f},
            RgbColor{0.24f, 0.32f, 0.52f}
        };
    }
    if (presetName == "mint") {
        return WindowPalette{
            RgbColor{0.91f, 0.98f, 0.95f},
            RgbColor{0.64f, 0.88f, 0.83f}
        };
    }
    // Default: "white"
    return WindowPalette{
        RgbColor{0.99f, 0.995f, 1.0f},
        RgbColor{0.80f, 0.89f, 0.98f}
    };
}

inline WallpaperPalette ResolvePresetWallpaperPalette(std::string_view presetName) noexcept {
    if (presetName == "warm") {
        return WallpaperPalette{
            RgbColor{0.48f, 0.28f, 0.22f},
            RgbColor{0.72f, 0.42f, 0.30f},
            RgbColor{0.93f, 0.68f, 0.49f},
            RgbColor{0.76f, 0.50f, 0.56f},
            RgbColor{0.98f, 0.84f, 0.68f}
        };
    }
    if (presetName == "dark") {
        return WallpaperPalette{
            RgbColor{0.07f, 0.10f, 0.18f},
            RgbColor{0.12f, 0.18f, 0.31f},
            RgbColor{0.24f, 0.32f, 0.50f},
            RgbColor{0.28f, 0.26f, 0.44f},
            RgbColor{0.45f, 0.40f, 0.56f}
        };
    }
    if (presetName == "mint") {
        return WallpaperPalette{
            RgbColor{0.14f, 0.38f, 0.36f},
            RgbColor{0.24f, 0.56f, 0.52f},
            RgbColor{0.48f, 0.78f, 0.74f},
            RgbColor{0.40f, 0.64f, 0.66f},
            RgbColor{0.76f, 0.90f, 0.84f}
        };
    }
    // Default: "blue"
    return WallpaperPalette{};
}

enum class FrameRateTier : std::uint8_t {
    Sleep0Fps = 0,
    Calm30Fps = 1,
    Active60Fps = 2
};

struct DippedWindow {
    float left = 0.0f;            // Normalized [0, 1] across taskbar width
    float right = 0.0f;           // Normalized [0, 1] across taskbar width
    float penetrationPx = 0.0f;   // Depth past trigger threshold (taskbar top or bottom) in logical pixels
    float taskbarHeightPx = 46.0f;
    float vxNormalized = 0.0f;    // Horizontal velocity in taskbar-widths/sec
    float vyPixels = 0.0f;        // Vertical velocity in px/sec (+down, -up)
    bool isSnapped = false;       // True only when bottom edge rests flush with taskbar top (Win11 Snap)
    bool triggerAtTaskbarBottom = false; // True when dip triggers after crossing taskbar bottom edge
};

struct DesktopSnapshot {
    bool hasMaximizedWindow = false;
    bool isSuppressed = false;         // Passive avoidance (fullscreen/QUNS, lock screen, display off, suspend): freeze at 0 fps
    bool isUserPaused = false;         // Active user pause: smoothly drain river & shoreline to transparent, then 0 fps sleep
    bool systemUsesLightTheme = false; // true => dark taskbar text, false => white taskbar text
    std::uint32_t taskbarWidthPx = 1920;
    std::uint32_t taskbarHeightPx = 48;
    std::vector<DippedWindow> dippedWindows;
    std::string colorPreset = "white";
    bool hasLiveWallpaperPalette = false;
    WallpaperPalette liveWallpaperPalette{};
    bool hasLiveWindowPalette = false;
    WindowPalette liveWindowPalette{};
    bool hasDualSplit = false;
    float splitBoundaryX = 0.5f;
    bool hasLiveSecondaryWindowPalette = false;
    WindowPalette liveSecondaryWindowPalette{};
    float mouseX = 0.5f;
    float mouseEnergy = 0.0f;          // Reserved; fixed to 0.0 in Stage 1
};

struct RenderFrame {
    // 64 x 1 RGBA8 texture bytes:
    // R = localTide, G = localWinIn (with slope diffusion), B = localAttach, A = localWinOutMask
    std::array<std::uint8_t, kTideSampleCount * 4> tideTexBytes{};
    float maxTide = 0.0f;
    float avgTide = 0.0f;
    float avgVelocity = 0.0f;
    float simTime = 0.0f;
    float attached = 0.0f;
    float shorelineSmooth = 1.0f;
    float mouseX = 0.5f;
    float mouseEnergy = 0.0f;

    // Multi-layer concurrent pigment streams (up to 8 simultaneous layers per channel for zero-pop continuity)
    std::array<PigmentLayerState, kMaxPigmentLayers> primaryLayers{};
    std::array<PigmentLayerState, kMaxPigmentLayers> secondaryLayers{};

    // Summary fields mirroring the newest incoming / newest outgoing layers (diagnostics & compatibility)
    RgbColor prevWin{0.99f, 0.995f, 1.0f};
    RgbColor prevMid{0.80f, 0.89f, 0.98f};
    RgbColor nextWin{0.99f, 0.995f, 1.0f};
    RgbColor nextMid{0.80f, 0.89f, 0.98f};
    float swapT = 0.0f;                 // Alias of pigmentInT for compatibility
    float pigmentInT = 0.0f;            // [0, 1] active window-pigment global inflow progress
    float pigmentOutT = 1.0f;           // [0, 1] outgoing/washed-out pigment progress (1.0 = cleared)
    float pigmentOutPeak = 0.0f;        // [0, 1] captured inProgress at handoff (C0 mid-interrupt)
    bool pigmentOutUseLiveMask = false; // false = exit wash-out (use A), true = in-window swap (use max(G, A))
    float prevSeed = 0.0f;
    float currSeed = 0.0f;

    // Secondary window pigment slot (Step 2A-2: right pane in Win11 dual split-screen)
    RgbColor secPrevWin{0.99f, 0.995f, 1.0f};
    RgbColor secPrevMid{0.80f, 0.89f, 0.98f};
    RgbColor secNextWin{0.99f, 0.995f, 1.0f};
    RgbColor secNextMid{0.80f, 0.89f, 0.98f};
    float secPigmentInT = 0.0f;
    float secPigmentOutT = 1.0f;
    float secPigmentOutPeak = 0.0f;
    bool secPigmentOutUseLiveMask = false;
    float secPrevSeed = 0.0f;
    float secCurrSeed = 0.0f;

    float dualSplitWeight = 0.0f;       // Smooth [0, 1] dual-split blend (keeps outgoing right-pane streams visible while washing out)
    float splitBoundaryX = 0.5f;        // Smoothed normalized [0, 1] divider position
    float dualSplitDive = 0.0f;         // [0, 1] symmetric S-curve inflection progress (0 = off right edge, 1 = anchored at splitBoundaryX)

    float windowPigmentPresence = 0.0f; // [0, 1] max active window-pigment strength written by TideSim
    bool hasWindowPigmentSource = false;// true when maximized/snapped/submerged window is supplying pigment

    WallpaperPalette wallpaper{};
    bool systemUsesLightTheme = false;
    FrameRateTier targetFpsTier = FrameRateTier::Calm30Fps;
};

} // namespace tintide
