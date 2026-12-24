#pragma once

#include <string>

namespace tintide {

struct AppConfig {
    float flowSpeed = 0.28f;          // [0.10, 1.00]
    float laziness = 1.0f;            // [0.40, 1.60]
    float tideSlopeWidth = 2.0f;      // [0.30, 5.00] symmetric slope scale (1.0 => 8.0% taskbar width per side)
    int windowColorPercent = 40;      // [10, 75] window pigment ratio in percent (40 => baseline 4:6)
    float streamSharpness = 0.50f;    // [0.00, 1.00] 0=soft misty blend, 0.5=balanced default, 1=crisp weave
    bool enableShoreline = true;            // Flowing micro-river at bottom edge in desktop state
    int shorelineMinPx = 0;                 // [0, 20] logical px lower bound of desktop bottom shoreline
    int shorelineMaxPx = 5;                 // [0, 20] logical px upper bound of desktop bottom shoreline (>= shorelineMinPx)
    bool enableSnapTide = true;             // Win11 snap-fit split windows trigger taskbar tide rise
    bool enableWindowDipTide = true;        // Floating windows dipped into taskbar trigger tide rise
    std::string windowDipTriggerMode = "top"; // "top" (cross taskbar top) | "bottom" (cross taskbar bottom)
    bool enableBowWave = true;              // Subtle bow-wave piling when submerged window moves horizontally
    std::string trayReadabilityMode = "off"; // "off" | "shadow" (TAP DropShadow) | "fluid" (gentle shader softening)
    std::string colorMode = "live";           // "live" | "preset"
    std::string wallpaperSampleMode = "taskbar"; // "taskbar" (taskbar only) | "whole" (full wallpaper) | "focal" (visual focus)
    std::string windowSampleMode = "hybrid";  // "hybrid" (border + content) | "edge" (border adjacent only)
    int windowBorderStartPx = 1;              // 0 | 1 (starting row offset from window bottom for border scan)
    int colorDebounceLevel = 4;               // [0, 10] (0 = zero debounce, 4 = balanced default, 10 = heavy)
    std::string colorPreset = "white";        // "white" | "warm" | "dark" | "mint" (window fallback / preset mode)
    std::string wallpaperColorPreset = "blue"; // "blue" | "warm" | "dark" | "mint" (wallpaper fallback / preset mode)
    float submergedFullDepth = 1.00f;         // [0.50, 1.50] dipped window full-tide depth multiplier of taskbar height
    float windowPigmentStartTide = 0.45f;     // [0.20, 0.70] tide ratio where fullscreen/snapped window pigment starts
    float slopeFlowFollow = 0.96f;            // [0.20, 1.00] stream compression/bending conformance along water contour
    bool enableRendering = true;              // Master toggle: false => pure transparent taskbar mode (0 fps sleep)
    std::string performanceMode = "smooth";   // "smooth" (60/30 fps) | "eco" (30/20 fps) | "ultra_eco" (15/15 fps)
    bool autoCheckUpdate = true;              // Startup (15s) + every 12h silent GitHub Releases check
    std::string updateNotifyMode = "once";    // "off" | "once" | "every_launch"
    std::string lastNotifiedUpdateTag;        // Last tag notified when updateNotifyMode == "once"
    bool enableVerboseLogs = false;           // Record high-frequency DEBUG diagnostics when enabled
};

} // namespace tintide
