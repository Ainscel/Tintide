#pragma once

#include "core/types.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace tintide {

// Pure C++20 aggregation of suppression sources:
// - Display-frozen sources (fullscreen/QUNS, lock screen, display off, suspend):
//   taskbar is occluded or screen is off -> freeze last SwapChain frame & sim state at 0 fps.
// - Active user pause (userPaused):
//   smoothly drain the river & shoreline to fully transparent, then enter 0 fps sleep.
struct SuppressionFlags {
    bool fullscreenOrQuns = false;
    bool sessionLocked = false;
    bool displayOff = false;
    bool systemSuspended = false;
    bool userPaused = false;
    bool renderingDisabled = false;

    [[nodiscard]] bool IsDisplayFrozen() const noexcept {
        return fullscreenOrQuns || sessionLocked || displayOff || systemSuspended;
    }

    [[nodiscard]] bool IsUserPaused() const noexcept {
        return userPaused || renderingDisabled;
    }

    [[nodiscard]] bool Any() const noexcept {
        return IsDisplayFrozen() || IsUserPaused();
    }

    [[nodiscard]] bool NeedsQunsRecheck() const noexcept {
        return fullscreenOrQuns && !sessionLocked && !displayOff && !systemSuspended && !IsUserPaused();
    }

    [[nodiscard]] bool operator==(const SuppressionFlags&) const noexcept = default;

    [[nodiscard]] std::string DescribeFrozenReasons() const {
        std::string out;
        auto append = [&out](const char* tag) {
            if (!out.empty()) {
                out += ", ";
            }
            out += tag;
        };
        if (sessionLocked) {
            append("sessionLocked");
        }
        if (displayOff) {
            append("displayOff");
        }
        if (systemSuspended) {
            append("systemSuspended");
        }
        if (fullscreenOrQuns) {
            append("fullscreenOrQuns");
        }
        return out.empty() ? std::string("none") : out;
    }

    [[nodiscard]] std::string DescribeReasons() const {
        std::string out;
        auto append = [&out](const char* tag) {
            if (!out.empty()) {
                out += ", ";
            }
            out += tag;
        };
        if (renderingDisabled) {
            append("renderingDisabled");
        }
        if (userPaused) {
            append("userPaused");
        }
        if (sessionLocked) {
            append("sessionLocked");
        }
        if (displayOff) {
            append("displayOff");
        }
        if (systemSuspended) {
            append("systemSuspended");
        }
        if (fullscreenOrQuns) {
            append("fullscreenOrQuns");
        }
        return out.empty() ? std::string("none") : out;
    }
};

struct MultiScreenSuppressionSummary {
    bool allFrozen = false;
    bool anyFullscreenOrQuns = false;

    [[nodiscard]] bool operator==(const MultiScreenSuppressionSummary&) const noexcept = default;
};

[[nodiscard]] inline MultiScreenSuppressionSummary ComputeMultiScreenSuppression(
    const SuppressionFlags& globalFlags,
    std::size_t totalScreens,
    std::size_t fullscreenSuppressedScreens
) noexcept {
    MultiScreenSuppressionSummary out{};
    const bool systemFrozen = globalFlags.sessionLocked || globalFlags.displayOff || globalFlags.systemSuspended;
    out.anyFullscreenOrQuns = (fullscreenSuppressedScreens > 0);
    const bool allScreensFullscreen = (totalScreens > 0) && (fullscreenSuppressedScreens >= totalScreens);
    out.allFrozen = systemFrozen || allScreensFullscreen;
    return out;
}

[[nodiscard]] inline FrameRateTier AggregateFrameRateTiers(const std::vector<FrameRateTier>& tiers) noexcept {
    FrameRateTier highest = FrameRateTier::Sleep0Fps;
    for (FrameRateTier tier : tiers) {
        if (static_cast<std::uint8_t>(tier) > static_cast<std::uint8_t>(highest)) {
            highest = tier;
        }
    }
    return highest;
}

} // namespace tintide
