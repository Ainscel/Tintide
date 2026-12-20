#pragma once

#include <string>

namespace tintide {

// Pure C++20 aggregation of all suppression sources that force the river into
// transparent 0 fps sleep (fullscreen/QUNS, lock screen, display off, suspend, user pause).
struct SuppressionFlags {
    bool fullscreenOrQuns = false;
    bool sessionLocked = false;
    bool displayOff = false;
    bool systemSuspended = false;
    bool userPaused = false;

    [[nodiscard]] bool Any() const noexcept {
        return fullscreenOrQuns || sessionLocked || displayOff || systemSuspended || userPaused;
    }

    [[nodiscard]] bool NeedsQunsRecheck() const noexcept {
        return fullscreenOrQuns && !sessionLocked && !displayOff && !systemSuspended && !userPaused;
    }

    [[nodiscard]] bool operator==(const SuppressionFlags&) const noexcept = default;

    [[nodiscard]] std::string DescribeReasons() const {
        std::string out;
        auto append = [&out](const char* tag) {
            if (!out.empty()) {
                out += ", ";
            }
            out += tag;
        };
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
