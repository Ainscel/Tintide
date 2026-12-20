#include "sensors/window_sensor.hpp"

#include "core/logger.hpp"

#include <dwmapi.h>
#include <shellapi.h>

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace tintide::sensors {

namespace {

// Single UI-thread instance pointer (SetWinEventHook with WINEVENT_OUTOFCONTEXT
// invokes callbacks exclusively on the thread that installed the hook).
WindowSensor* gActiveWindowSensor = nullptr;

constexpr double kMinDragScanIntervalMs = 8.0;
constexpr UINT kCoalesceTimerMs = 16;
constexpr UINT kVelocityDecayTimerMs = 33;

bool IsIgnoredShellOrOverlayClass(std::wstring_view className) noexcept {
    static constexpr std::array<std::wstring_view, 16> kIgnoredClasses = {
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"Shell_InputSwitchTopLevelWindow",
        L"Windows.UI.Core.CoreWindow",
        L"XamlExplorerHostIslandWindow",
        L"TopLevelWindowForOverflowXamlIsland",
        L"NotifyIconOverflowWindow",
        L"TaskListThumbnailWnd",
        L"MultitaskingViewFrame",
        L"ForegroundStaging",
        L"EdgeUiInputTopWndClass",
        L"NativeHWNDHost",
        L"Windows.UI.Input.InputSite.WindowClass",
        L"IME",
        L"MSCTFIME UI",
        L"tooltips_class32"
    };
    for (std::wstring_view ignored : kIgnoredClasses) {
        if (className == ignored) {
            return true;
        }
    }
    return false;
}

bool IsDesktopShellHost(HWND hwnd, std::wstring_view className) noexcept {
    if (className != L"Progman" && className != L"WorkerW") {
        return false;
    }
    return ::FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
}

bool IsFullscreenUserNotificationActive() noexcept {
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    const HRESULT hr = ::SHQueryUserNotificationState(&state);
    if (FAILED(hr)) {
        return false;
    }
    return state == QUNS_RUNNING_D3D_FULL_SCREEN ||
           state == QUNS_BUSY ||
           state == QUNS_NOT_PRESENT;
}

struct EnumWindowsContext {
    HWND hostHwnd = nullptr;
    HWND foregroundHwnd = nullptr;
    HWND movingHwnd = nullptr;
    DWORD ownPid = 0;
    std::vector<ObservedWindow>* outWindows = nullptr;
};

BOOL CALLBACK EnumTopLevelWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumWindowsContext*>(lParam);
    if (ctx == nullptr || ctx->outWindows == nullptr || hwnd == nullptr) {
        return TRUE;
    }
    if (hwnd == ctx->hostHwnd) {
        return TRUE;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ctx->ownPid) {
        return TRUE;
    }

    wchar_t classBuf[128]{};
    const int classLen = ::GetClassNameW(hwnd, classBuf, static_cast<int>(std::size(classBuf)));
    const std::wstring_view className(classBuf, classLen > 0 ? static_cast<std::size_t>(classLen) : 0u);

    // Stop Z-Order traversal upon reaching the desktop shell layer (Progman / WorkerW with SHELLDLL_DefView).
    // Windows behind this layer are hidden by Show Desktop (Win+D) or are live wallpaper renderers.
    if (IsDesktopShellHost(hwnd, className)) {
        ObservedWindow desktopMarker{};
        desktopMarker.id = reinterpret_cast<std::uint64_t>(hwnd);
        desktopMarker.isDesktopShell = true;
        ctx->outWindows->push_back(desktopMarker);
        return FALSE;
    }

    if (className == L"Progman" || className == L"WorkerW" || IsIgnoredShellOrOverlayClass(className)) {
        return TRUE;
    }

    if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return TRUE;
    }

    // Filter cloaked windows (other virtual desktops, suspended UWP/WinUI apps, hidden shell hosts).
    DWORD cloaked = 0;
    const HRESULT hrCloak = ::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (SUCCEEDED(hrCloak) && cloaked != 0) {
        return TRUE;
    }

    const LONG_PTR exStyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0 || (exStyle & WS_EX_NOACTIVATE) != 0) {
        return TRUE;
    }
    // Skip click-through transparent overlays (HUDs, FPS counters, screen annotation overlays)
    // and completely invisible alpha=0 layered windows.
    if ((exStyle & WS_EX_LAYERED) != 0) {
        if ((exStyle & WS_EX_TRANSPARENT) != 0) {
            return TRUE;
        }
        BYTE alpha = 255;
        DWORD flags = 0;
        if (::GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) &&
            (flags & LWA_ALPHA) != 0 && alpha == 0) {
            return TRUE;
        }
    }

    RECT bounds{};
    const HRESULT hrBounds = ::DwmGetWindowAttribute(
        hwnd,
        DWMWA_EXTENDED_FRAME_BOUNDS,
        &bounds,
        sizeof(bounds)
    );
    if (FAILED(hrBounds)) {
        if (!::GetWindowRect(hwnd, &bounds)) {
            return TRUE;
        }
    }

    if ((bounds.right - bounds.left) < 40 || (bounds.bottom - bounds.top) < 40) {
        return TRUE;
    }

    ObservedWindow item{};
    item.id = reinterpret_cast<std::uint64_t>(hwnd);
    item.bounds = RectI{bounds.left, bounds.top, bounds.right, bounds.bottom};
    item.isMaximized = (::IsZoomed(hwnd) != FALSE);
    item.isForeground = (hwnd == ctx->foregroundHwnd);
    item.isBeingMovedOrSized = (hwnd == ctx->movingHwnd);
    ctx->outWindows->push_back(item);
    return TRUE;
}

std::string DescribeClassification(const DesktopClassification& c) {
    std::string out;
    if (c.isSuppressed) {
        out = "Suppressed";
    } else if (c.hasMaximizedWindow) {
        out = "Maximized";
    } else if (!c.dippedWindows.empty()) {
        out = "Localized(dips=" + std::to_string(c.dippedWindows.size()) +
              ", snapped=" + std::to_string(c.snappedSpanCount) + ")";
    } else {
        out = "Desktop";
    }
    return out;
}

} // namespace

bool WindowSensor::Start(
    HWND hostHwnd,
    UINT_PTR coalesceTimerId,
    UINT_PTR decayTimerId,
    const TaskbarMetrics& initialMetrics,
    ClassificationCallback onClassification,
    TaskbarLocationCallback onTaskbarLocationChanged
) {
    Stop();

    hostHwnd_ = hostHwnd;
    taskbarHwnd_ = initialMetrics.hwnd;
    ownPid_ = ::GetCurrentProcessId();
    coalesceTimerId_ = coalesceTimerId;
    decayTimerId_ = decayTimerId;
    geometry_ = TaskbarTracker::ToGeometry(initialMetrics);
    onClassification_ = std::move(onClassification);
    onTaskbarLocationChanged_ = std::move(onTaskbarLocationChanged);
    startTime_ = std::chrono::steady_clock::now();
    lastScanTime_ = startTime_ - std::chrono::seconds(1);
    velocityTracker_.Clear();
    hasPublishedOnce_ = false;
    movingHwnd_ = nullptr;

    gActiveWindowSensor = this;

    struct HookRange {
        DWORD minEvent;
        DWORD maxEvent;
        const char* label;
    };
    static constexpr std::array<HookRange, 7> kRanges = {{
        {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, "FOREGROUND"},
        {EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, "MOVESIZE"},
        {EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, "MINIMIZE"},
        {EVENT_SYSTEM_DESKTOPSWITCH, EVENT_SYSTEM_DESKTOPSWITCH, "DESKTOPSWITCH"},
        {EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, "DESTROY/SHOW/HIDE"},
        {EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, "LOCATIONCHANGE"},
        {EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, "CLOAKED/UNCLOAKED"}
    }};

    std::size_t installed = 0;
    for (std::size_t i = 0; i < kRanges.size(); ++i) {
        HWINEVENTHOOK h = ::SetWinEventHook(
            kRanges[i].minEvent,
            kRanges[i].maxEvent,
            nullptr,
            &WindowSensor::WinEventProc,
            0,
            0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS
        );
        if (h != nullptr) {
            hooks_[i].Reset(h);
            ++installed;
        } else {
            LogError(
                "WindowSensor",
                std::string("SetWinEventHook(") + kRanges[i].label + ") failed: " +
                    Logger::FormatWin32Error(::GetLastError())
            );
        }
    }

    LogInfo(
        "WindowSensor",
        "Installed " + std::to_string(installed) + "/" + std::to_string(kRanges.size()) +
            " WinEvent hooks on UI thread."
    );

    ScanNow();
    return installed > 0;
}

void WindowSensor::Stop() {
    if (hostHwnd_ != nullptr) {
        if (coalesceTimerArmed_) {
            ::KillTimer(hostHwnd_, coalesceTimerId_);
            coalesceTimerArmed_ = false;
        }
        if (decayTimerArmed_) {
            ::KillTimer(hostHwnd_, decayTimerId_);
            decayTimerArmed_ = false;
        }
    }

    for (auto& hook : hooks_) {
        hook.Reset();
    }
    if (gActiveWindowSensor == this) {
        gActiveWindowSensor = nullptr;
    }

    velocityTracker_.Clear();
    movingHwnd_ = nullptr;
    hostHwnd_ = nullptr;
    taskbarHwnd_ = nullptr;
    onClassification_ = nullptr;
    onTaskbarLocationChanged_ = nullptr;
}

void WindowSensor::UpdateTaskbarMetrics(const TaskbarMetrics& metrics) {
    taskbarHwnd_ = metrics.hwnd;
    geometry_ = TaskbarTracker::ToGeometry(metrics);
    ScanNow();
}

void WindowSensor::HandleTimer(UINT_PTR timerId) {
    if (timerId == coalesceTimerId_) {
        if (hostHwnd_ != nullptr) {
            ::KillTimer(hostHwnd_, coalesceTimerId_);
        }
        coalesceTimerArmed_ = false;
        ScanNow();
        return;
    }

    if (timerId == decayTimerId_) {
        ScanNow();
    }
}

void CALLBACK WindowSensor::WinEventProc(
    HWINEVENTHOOK /*hook*/,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD /*idEventThread*/,
    DWORD /*dwmsEventTime*/
) {
    if (gActiveWindowSensor != nullptr) {
        gActiveWindowSensor->OnWinEvent(event, hwnd, idObject, idChild);
    }
}

void WindowSensor::OnWinEvent(DWORD event, HWND hwnd, LONG idObject, LONG idChild) {
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || hwnd == nullptr) {
        return;
    }
    if (hwnd == hostHwnd_) {
        return;
    }

    if (hwnd == taskbarHwnd_ && event == EVENT_OBJECT_LOCATIONCHANGE) {
        if (onTaskbarLocationChanged_) {
            onTaskbarLocationChanged_();
        }
        return;
    }

    if (event == EVENT_SYSTEM_MOVESIZESTART) {
        movingHwnd_ = hwnd;
        ScanNow();
        return;
    }
    if (event == EVENT_SYSTEM_MOVESIZEEND) {
        if (movingHwnd_ == hwnd) {
            movingHwnd_ = nullptr;
        }
        ScanNow();
        return;
    }
    if (event == EVENT_OBJECT_DESTROY && movingHwnd_ == hwnd) {
        movingHwnd_ = nullptr;
    }

    if (event == EVENT_OBJECT_LOCATIONCHANGE) {
        // Ignore child windows & invisible windows at minimal cost during high-rate events.
        if (!::IsWindowVisible(hwnd) || ::GetAncestor(hwnd, GA_ROOT) != hwnd) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        const double elapsedMs = std::chrono::duration<double, std::milli>(now - lastScanTime_).count();
        if (elapsedMs >= kMinDragScanIntervalMs) {
            ScanNow();
        } else {
            ArmCoalesceTimer();
        }
        return;
    }

    // Discrete window lifecycle/focus transitions: coalesce slightly if a burst is already happening,
    // otherwise scan immediately for instant visual responsiveness.
    const auto now = std::chrono::steady_clock::now();
    const double elapsedMs = std::chrono::duration<double, std::milli>(now - lastScanTime_).count();
    if (elapsedMs >= 4.0) {
        ScanNow();
    } else {
        ArmCoalesceTimer();
    }
}

void WindowSensor::ArmCoalesceTimer() {
    if (hostHwnd_ != nullptr && !coalesceTimerArmed_) {
        if (::SetTimer(hostHwnd_, coalesceTimerId_, kCoalesceTimerMs, nullptr) != 0) {
            coalesceTimerArmed_ = true;
        }
    }
}

void WindowSensor::UpdateDecayTimer(bool activeVelocity) {
    if (hostHwnd_ == nullptr) {
        return;
    }
    if (activeVelocity && !decayTimerArmed_) {
        if (::SetTimer(hostHwnd_, decayTimerId_, kVelocityDecayTimerMs, nullptr) != 0) {
            decayTimerArmed_ = true;
        }
    } else if (!activeVelocity && decayTimerArmed_) {
        ::KillTimer(hostHwnd_, decayTimerId_);
        decayTimerArmed_ = false;
    }
}

double WindowSensor::NowSeconds() const noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime_).count();
}

void WindowSensor::ScanNow() {
    lastScanTime_ = std::chrono::steady_clock::now();

    std::vector<ObservedWindow> observed;
    observed.reserve(24);

    EnumWindowsContext enumCtx{};
    enumCtx.hostHwnd = hostHwnd_;
    enumCtx.foregroundHwnd = ::GetForegroundWindow();
    enumCtx.movingHwnd = movingHwnd_;
    enumCtx.ownPid = ownPid_;
    enumCtx.outWindows = &observed;

    ::EnumWindows(&EnumTopLevelWindowsProc, reinterpret_cast<LPARAM>(&enumCtx));

    const bool qunsFullscreen = IsFullscreenUserNotificationActive();
    const DesktopClassification current = EvaluateDesktopWindows(
        observed,
        geometry_,
        velocityTracker_,
        NowSeconds(),
        qunsFullscreen
    );

    UpdateDecayTimer(current.hasActiveVelocity);

    const bool stateChanged =
        !hasPublishedOnce_ ||
        current.isSuppressed != lastClassification_.isSuppressed ||
        current.hasMaximizedWindow != lastClassification_.hasMaximizedWindow ||
        current.snappedSpanCount != lastClassification_.snappedSpanCount ||
        current.dippedWindows.size() != lastClassification_.dippedWindows.size();

    if (stateChanged) {
        LogInfo(
            "WindowSensor",
            "Desktop state: " +
                (hasPublishedOnce_ ? (DescribeClassification(lastClassification_) + " -> ") : std::string("Initial -> ")) +
                DescribeClassification(current)
        );
    }

    lastClassification_ = current;
    hasPublishedOnce_ = true;

    if (onClassification_) {
        onClassification_(lastClassification_);
    }
}

} // namespace tintide::sensors
