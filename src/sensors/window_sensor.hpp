#pragma once

#include "core/raii.hpp"
#include "sensors/taskbar_tracker.hpp"
#include "sensors/window_classifier.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace tintide::sensors {

struct ScreenClassification {
    std::uint64_t taskbarKey = 0;
    bool isPrimary = false;
    DesktopClassification classification{};
};

// Win11 UI-thread multi-monitor desktop window sensor backed by SetWinEventHook + EnumWindows +
// DWMWA_EXTENDED_FRAME_BOUNDS + DWMWA_CLOAKED + SHQueryUserNotificationState.
// Must be started, ticked, and stopped on the UI message-pump thread.
class WindowSensor {
public:
    using MultiClassificationCallback = std::function<void(const std::vector<ScreenClassification>&)>;
    using TaskbarLocationCallback = std::function<void()>;

    WindowSensor() = default;
    ~WindowSensor() { Stop(); }

    WindowSensor(const WindowSensor&) = delete;
    WindowSensor& operator=(const WindowSensor&) = delete;

    bool Start(
        HWND hostHwnd,
        UINT_PTR coalesceTimerId,
        UINT_PTR decayTimerId,
        UINT_PTR settleTimerId,
        const std::vector<TaskbarMetrics>& initialTaskbars,
        MultiClassificationCallback onClassifications,
        TaskbarLocationCallback onTaskbarLocationChanged
    );
    void Stop();

    void UpdateTaskbars(const std::vector<TaskbarMetrics>& taskbars);
    void UpdateOptions(const WindowClassifierOptions& options);
    void HandleTimer(UINT_PTR timerId);
    void ScanNow(const char* trigger = "MANUAL");

    [[nodiscard]] std::vector<ScreenClassification> LastClassifications() const;

private:
    struct ScreenTrackState {
        std::uint64_t taskbarKey = 0;
        HWND taskbarHwnd = nullptr;
        HMONITOR monitor = nullptr;
        bool isPrimary = false;
        TaskbarGeometry geometry{};
        WindowVelocityTracker velocityTracker;
        ClassificationStabilizer stabilizer;
        DesktopClassification lastClassification{};
        bool hasPublishedOnce = false;
        std::string pendingDropDiag;
    };

    static void CALLBACK WinEventProc(
        HWINEVENTHOOK hook,
        DWORD event,
        HWND hwnd,
        LONG idObject,
        LONG idChild,
        DWORD idEventThread,
        DWORD dwmsEventTime
    );

    void SyncScreenStates(const std::vector<TaskbarMetrics>& taskbars);
    [[nodiscard]] bool IsTrackedTaskbarHwnd(HWND hwnd) const noexcept;
    void OnWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild);
    void ArmCoalesceTimer();
    void UpdateDecayTimer(bool activeVelocity);
    void ScheduleSettleTimer(UINT delayMs, int nextStage);
    void CancelSettleTimer();
    double NowSeconds() const noexcept;

    HWND hostHwnd_ = nullptr;
    UINT_PTR coalesceTimerId_ = 0;
    UINT_PTR decayTimerId_ = 0;
    UINT_PTR settleTimerId_ = 0;
    bool coalesceTimerArmed_ = false;
    bool decayTimerArmed_ = false;
    int settleStage_ = 0; // 0 = idle, 1 = short settle/confirm pending, 2 = long settle pending
    UINT activeSettleDelayMs_ = 0;

    std::vector<ScreenTrackState> screens_;
    WindowClassifierOptions options_{};
    HWND movingHwnd_ = nullptr;
    bool lastQunsQueryFailed_ = false;
    bool loggedIgnoredQuns_ = false;
    UserNotificationState lastIgnoredQunsState_ = UserNotificationState::Unknown;

    std::chrono::steady_clock::time_point startTime_{};
    std::chrono::steady_clock::time_point lastScanTime_{};

    std::array<UniqueWinEventHook, 7> hooks_{};
    MultiClassificationCallback onClassifications_;
    TaskbarLocationCallback onTaskbarLocationChanged_;
};

} // namespace tintide::sensors
