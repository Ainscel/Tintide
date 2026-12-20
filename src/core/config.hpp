#pragma once

#include <string>

namespace tintide {

struct AppConfig {
    float flowSpeed = 0.28f;          // [0.10, 1.00]
    float laziness = 1.0f;            // [0.40, 1.60]
    bool enableShoreline = true;      // 0~5px flowing micro-river at bottom edge
    bool enableBowWave = true;        // Subtle bow-wave piling when submerged window moves horizontally
    bool enableTrayClamp = true;      // Uniform luminance clamp/floor on right tray area
    std::string colorPreset = "white"; // "white" | "warm" | "dark" | "mint"
};

} // namespace tintide
