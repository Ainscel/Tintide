#pragma once

#include <string>

namespace tintide {

struct AppConfig {
    float flowSpeed = 0.28f;          // [0.10, 1.00]
    float laziness = 1.0f;            // [0.40, 1.60]
    bool enableShoreline = true;            // 0~5px flowing micro-river at bottom edge
    bool enableBowWave = true;              // Subtle bow-wave piling when submerged window moves horizontally
    bool enableTrayClamp = true;            // Uniform luminance clamp/floor on right tray area
    std::string colorMode = "live";         // "live" | "preset"
    bool wallpaperSampleAboveTaskbar = true; // true = taskbar + 0.65xH above; false = taskbar area only
    std::string colorPreset = "white";      // "white" | "warm" | "dark" | "mint" (fallback / preset mode)
};

} // namespace tintide
