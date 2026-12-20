#pragma once

#include <string>

namespace tintide::sensors {

struct WallpaperProbeSummary {
    bool wgcSupported = false;
    bool borderControlAvailable = false;
    bool borderDisableSucceeded = false;
    bool staticWallpaperReadable = false;
    bool dynamicWallpaperFound = false;
    bool wallpaperWgcCaptured = false;
    bool appWindowWgcCaptured = false;
    std::string staticWallpaperPath;
    std::string dynamicWallpaperDesc;
    std::string appWindowDesc;
};

// Runs a read-only Build 26300 desktop wallpaper hierarchy & WinRT WGC sanity probe.
// Writes detailed diagnostics to the Tintide logger and prints a concise summary to stdout.
WallpaperProbeSummary RunWallpaperAndWgcProbe();

} // namespace tintide::sensors
