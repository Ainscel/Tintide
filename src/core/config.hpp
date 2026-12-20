#pragma once

#include <string>

namespace tintide {

struct AppConfig {
    float flowSpeed = 0.28f;          // [0.10, 1.00]
    float laziness = 1.0f;            // [0.40, 1.60]
    float tideSlopeWidth = 1.0f;      // [0.30, 2.50] symmetric slope scale (1.0 => 8.0% taskbar width per side)
    bool enableShoreline = true;            // 0~5px flowing micro-river at bottom edge
    bool enableBowWave = true;              // Subtle bow-wave piling when submerged window moves horizontally
    bool enableTrayClamp = true;            // Uniform luminance clamp/floor on right tray area
    std::string colorMode = "live";           // "live" | "preset"
    bool wallpaperSampleAboveTaskbar = true;  // true = taskbar + 0.65xH above; false = taskbar area only
    std::string windowSampleMode = "hybrid";  // "hybrid" (border + content) | "edge" (border adjacent only)
    int windowBorderStartPx = 1;              // 0 | 1 (starting row offset from window bottom for border scan)
    int colorDebounceLevel = 4;               // [0, 10] (0 = zero debounce, 4 = balanced default, 10 = heavy)
    std::string colorPreset = "white";        // "white" | "warm" | "dark" | "mint" (fallback / preset mode)
};

} // namespace tintide
