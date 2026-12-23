#pragma once

#include <string>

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

} // namespace tintide
