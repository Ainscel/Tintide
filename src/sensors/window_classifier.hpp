#pragma once

#include "core/types.hpp"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace tintide::sensors {

// Pure C++20 geometry & classification layer (ZERO Windows/DX/WinRT headers)
// so desktop window evaluation, snap-fit merging, and velocity tracking can be
// exhaustively unit-tested without live HWNDs.

struct RectI {
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t right = 0;
    std::int32_t bottom = 0;

    [[nodiscard]] std::int32_t Width() const noexcept { return right - left; }
    [[nodiscard]] std::int32_t Height() const noexcept { return bottom - top; }
    [[nodiscard]] bool IsValid() const noexcept { return right > left && bottom > top; }
};

struct TaskbarGeometry {
    RectI taskbarRect{0, 1020, 1920, 1080};
    RectI monitorRect{0, 0, 1920, 1080};
    RectI workAreaRect{0, 0, 1920, 1020};
    float dpiScale = 1.25f;
};

struct ObservedWindow {
    std::uint64_t id = 0;
    RectI bounds{};
    bool isMaximized = false;
    bool isForeground = false;
    bool isBeingMovedOrSized = false;
    bool isDesktopShell = false; // Progman / WorkerW owning SHELLDLL_DefView
};

struct DesktopClassification {
    bool hasMaximizedWindow = false;
    bool isSuppressed = false;
    bool hasActiveVelocity = false;
    std::size_t snappedSpanCount = 0;
    std::vector<DippedWindow> dippedWindows;
};

class WindowVelocityTracker {
public:
    void Clear() noexcept;

    void Observe(
        std::uint64_t id,
        float leftNorm,
        float rightNorm,
        float bottomLogicalPx,
        double nowSec,
        float& outVxNormalized,
        float& outVyLogicalPx
    );

    void PruneExcept(const std::vector<std::uint64_t>& activeIds);
    [[nodiscard]] bool HasActiveVelocity() const noexcept;

private:
    struct TrackEntry {
        float centerXNorm = 0.0f;
        float bottomLogicalPx = 0.0f;
        double lastSampleSec = 0.0;
        double lastMovedSec = 0.0;
        float vxNormalized = 0.0f;
        float vyLogicalPx = 0.0f;
    };

    std::unordered_map<std::uint64_t, TrackEntry> entries_;
};

DesktopClassification EvaluateDesktopWindows(
    const std::vector<ObservedWindow>& zOrderedWindows,
    const TaskbarGeometry& geom,
    WindowVelocityTracker& velocityTracker,
    double nowSec,
    bool userNotificationFullscreen
);

} // namespace tintide::sensors
