#pragma once

#include <string>

namespace tintide {

struct PreviewConfig {
    std::string mode = "max";       // "desktop" | "max" | "dip" (Step 1B preview; replaced by sensors in 1C)
    std::string themeMode = "auto"; // "auto" | "dark" (white text) | "light" (black text)
    float dipLeft = 0.28f;          // Normalized [0.0, 1.0] across taskbar width
    float dipRight = 0.66f;         // Normalized [0.0, 1.0] across taskbar width
    float dipDepthPx = 26.0f;       // Logical penetration depth below taskbar top edge (px)
};

struct AppConfig {
    float flowSpeed = 0.28f;          // [0.10, 1.00]
    float laziness = 1.0f;            // [0.40, 1.60]
    bool enableShoreline = true;      // 0~5px flowing micro-river at bottom edge
    bool enableBowWave = true;        // Subtle bow-wave piling when submerged window moves horizontally
    bool enableTrayClamp = true;      // Uniform luminance clamp/floor on right tray area
    std::string colorPreset = "white"; // "white" | "warm" | "dark" | "mint"
    PreviewConfig preview{};
};

} // namespace tintide
