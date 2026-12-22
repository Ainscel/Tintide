#pragma once

#include "core/raii.hpp"
#include "sensors/taskbar_tracker.hpp"
#include "sensors/window_classifier.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>

namespace tintide::sensors {

// Win11 UI-thread desktop window sensor backed by SetWinEventHook + EnumWindows +
// DWMWA_EXTENDED_FRAME_BOUNDS + DWMWA_CLOAKED + SHQueryUserNotificationState.
// Must be started, ticked, and stopped on the UI message-pump thread.
class WindowSensor {
public:
    using ClassificationCallback = std::function<void(const DesktopClassification&)>;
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
        const TaskbarMetrics& initialMetrics,
        ClassificationCallback onClassification,
        TaskbarLocationCallback onTaskbarLocationChanged
    );
    void Stop();

    void UpdateTaskbarMetrics(const TaskbarMetrics& metrics);
    void UpdateOptions(const WindowClassifierOptions& options);
    void HandleTimer(UINT_PTR timerId);
    void ScanNow(const char* trigger = "MANUAL");

    [[nodiscard]] const DesktopClassification& LastClassification() const noexcept {
        return lastClassification_;
    }

private:
    static void CALLBACK WinEventProc(
        HWINEVENTHOOK hook,
        DWORD event,
        HWND hwnd,
        LONG idObject,
        LONG idChild,
        DWORD idEventThread,
        DWORD dwmsEventTime
    );

    void OnWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild);
    void ArmCoalesceTimer();
    void UpdateDecayTimer(bool activeVelocity);
    void ScheduleSettleTimer(UINT delayMs, int nextStage);
    void CancelSettleTimer();
    double NowSeconds() const noexcept;

    HWND hostHwnd_ = nullptr;
    HWND taskbarHwnd_ = nullptr;
    UINT_PTR coalesceTimerId_ = 0;
    UINT_PTR decayTimerId_ = 0;
    UINT_PTR settleTimerId_ = 0;
    bool coalesceTimerArmed_ = false;
    bool decayTimerArmed_ = false;
    int settleStage_ = 0; // 0 = idle, 1 = short settle/confirm pending, 2 = long settle pending
    UINT activeSettleDelayMs_ = 0;

    TaskbarGeometry geometry_{};
    WindowClassifierOptions options_{};
    HWND movingHwnd_ = nullptr;
    WindowVelocityTracker velocityTracker_;
    ClassificationStabilizer stabilizer_;
    DesktopClassification lastClassification_{};
    bool hasPublishedOnce_ = false;
    bool lastQunsQueryFailed_ = false;
    bool loggedIgnoredQuns_ = false;
    UserNotificationState lastIgnoredQunsState_ = UserNotificationState::Unknown;
    std::string pendingDropDiag_;

    std::chrono::steady_clock::time_point startTime_{};
    std::chrono::steady_clock::time_point lastScanTime_{};

    std::array<UniqueWinEventHook, 7> hooks_{};
    ClassificationCallback onClassification_;
    TaskbarLocationCallback onTaskbarLocationChanged_;
};

} // namespace tintide::sensors
