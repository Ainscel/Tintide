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

// Platform-agnostic mirror of Win32 QUERY_USER_NOTIFICATION_STATE values for pure C++20 unit testing.
enum class UserNotificationState : std::uint8_t {
    Unknown = 0,
    NotPresent = 1,            // QUNS_NOT_PRESENT (lock screen / screensaver / fast user switch)
    Busy = 2,                  // QUNS_BUSY (broad; prone to post-game desktop/overlay false positives)
    RunningD3DFullScreen = 3,  // QUNS_RUNNING_D3D_FULL_SCREEN (exclusive Direct3D fullscreen)
    PresentationMode = 4,      // QUNS_PRESENTATION_MODE
    AcceptsNotifications = 5,  // QUNS_ACCEPTS_NOTIFICATIONS
    QuietTime = 6,             // QUNS_QUIET_TIME
    App = 7                    // QUNS_APP
};

[[nodiscard]] const char* UserNotificationStateName(UserNotificationState state) noexcept;

// Pure C++20 QUNS suppression policy:
// - NotPresent: always suppress (lock screen / screensaver / fast user switching).
// - RunningD3DFullScreen: suppress only when foreground is a real, visible, non-shell,
//   non-ignored-overlay application window (blocks post-game stuck QUNS on desktop).
// - Busy: never trusted standalone because Win11 can report QUNS_BUSY when Progman (Desktop)
//   is foreground after exiting a game; real borderless fullscreen / F11 video is caught by
//   EvaluateDesktopWindows's coversEntireMonitor check.
[[nodiscard]] bool ShouldSuppressForUserNotification(
    UserNotificationState state,
    bool foregroundIsRealAppWindow
) noexcept;

struct PigmentTargetWindow {
    std::uint64_t id = 0;
    RectI bounds{};
    float leftNorm = 0.0f;
    float rightNorm = 0.0f;
    bool isDippedSmallWindow = false;
    bool isSnapped = false;
    bool isMaximized = false;
    bool isForeground = false;
};

struct DesktopClassification {
    bool hasMaximizedWindow = false;
    bool isSuppressed = false;
    bool hasActiveVelocity = false;
    std::size_t snappedSpanCount = 0;
    std::uint64_t primaryMaximizedWindowId = 0;
    std::uint64_t fullscreenCoverWindowId = 0;
    PigmentTargetWindow primaryPigmentTarget{};
    PigmentTargetWindow secondaryPigmentTarget{};
    bool hasDualSplit = false;
    float splitBoundaryX = 0.5f;
    std::vector<DippedWindow> dippedWindows;
};

struct StabilizedClassification {
    bool shouldPublish = false;
    bool needsConfirmTimer = false;
    std::uint32_t confirmDelayMs = 0;
    bool pendingDropStarted = false;
    bool glitchAbsorbed = false;
    DesktopClassification published{};
};

// Pure C++20 post-maximize transient glitch filter:
// Right after entering Maximized (< 350ms), Win11 DWM / custom-chrome transitions can emit a
// brief (< 25ms) false Desktop reading. Deferring such an immediate drop by ~35ms absorbs the
// glitch cleanly while keeping steady-state Maximized -> Desktop exits at 0ms latency.
class ClassificationStabilizer {
public:
    static constexpr double kPostMaximizeGlitchWindowSec = 0.35;
    static constexpr double kPendingDropConfirmSec = 0.032;
    static constexpr std::uint32_t kConfirmTimerMs = 35u;

    void Reset() noexcept;

    [[nodiscard]] StabilizedClassification Update(
        const DesktopClassification& raw,
        double nowSec,
        bool isDragging
    );

    [[nodiscard]] bool HasPendingDrop() const noexcept { return pendingDrop_; }

private:
    bool hasPublished_ = false;
    DesktopClassification published_{};
    double lastMaximizedEnterSec_ = -1e9;
    bool pendingDrop_ = false;
    double pendingDropSinceSec_ = 0.0;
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

enum class WindowDipTriggerMode : std::uint8_t {
    TaskbarTop = 0,    // Start rising when window bottom crosses taskbar top edge
    TaskbarBottom = 1  // Start rising when window bottom crosses taskbar bottom edge
};

struct WindowClassifierOptions {
    bool enableSnapTide = true;
    bool enableWindowDipTide = true;
    WindowDipTriggerMode dipTriggerMode = WindowDipTriggerMode::TaskbarTop;

    [[nodiscard]] bool operator==(const WindowClassifierOptions&) const noexcept = default;
};

DesktopClassification EvaluateDesktopWindows(
    const std::vector<ObservedWindow>& zOrderedWindows,
    const TaskbarGeometry& geom,
    WindowVelocityTracker& velocityTracker,
    double nowSec,
    bool userNotificationFullscreen,
    const WindowClassifierOptions& options = {}
);

} // namespace tintide::sensors
