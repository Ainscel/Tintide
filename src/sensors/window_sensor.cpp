#include "sensors/window_sensor.hpp"

#include "core/logger.hpp"

#include <dwmapi.h>
#include <shellapi.h>

#include <array>
#include <sstream>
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
constexpr UINT kShortSettleTimerMs = 45;
constexpr UINT kLongSettleTimerMs = 200;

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

UserNotificationState QueryUserNotificationStateSafe(HRESULT& outHr) noexcept {
    QUERY_USER_NOTIFICATION_STATE rawState = QUNS_ACCEPTS_NOTIFICATIONS;
    outHr = ::SHQueryUserNotificationState(&rawState);
    if (FAILED(outHr)) {
        return UserNotificationState::Unknown;
    }
    switch (rawState) {
        case QUNS_NOT_PRESENT: return UserNotificationState::NotPresent;
        case QUNS_BUSY: return UserNotificationState::Busy;
        case QUNS_RUNNING_D3D_FULL_SCREEN: return UserNotificationState::RunningD3DFullScreen;
        case QUNS_PRESENTATION_MODE: return UserNotificationState::PresentationMode;
        case QUNS_ACCEPTS_NOTIFICATIONS: return UserNotificationState::AcceptsNotifications;
        case QUNS_QUIET_TIME: return UserNotificationState::QuietTime;
        case QUNS_APP: return UserNotificationState::App;
        default: return UserNotificationState::Unknown;
    }
}

std::string QueryWindowClassUtf8(HWND hwnd) {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return {};
    }
    wchar_t classBuf[128]{};
    const int classLen = ::GetClassNameW(hwnd, classBuf, static_cast<int>(std::size(classBuf)));
    if (classLen <= 0) {
        return {};
    }
    return Logger::WideToUtf8(std::wstring_view(classBuf, static_cast<std::size_t>(classLen)));
}

bool IsRealForegroundAppWindow(HWND hwnd, HWND hostHwnd) noexcept {
    if (hwnd == nullptr || hwnd == hostHwnd || !::IsWindow(hwnd)) {
        return false;
    }
    if (hwnd == ::GetDesktopWindow() || hwnd == ::GetShellWindow()) {
        return false;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return false;
    }

    wchar_t classBuf[128]{};
    const int classLen = ::GetClassNameW(hwnd, classBuf, static_cast<int>(std::size(classBuf)));
    const std::wstring_view className(classBuf, classLen > 0 ? static_cast<std::size_t>(classLen) : 0u);
    if (className == L"Progman" || className == L"WorkerW" || IsIgnoredShellOrOverlayClass(className)) {
        return false;
    }

    if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return false;
    }

    DWORD cloaked = 0;
    const HRESULT hrCloak = ::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (SUCCEEDED(hrCloak) && cloaked != 0) {
        return false;
    }

    const LONG_PTR exStyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0 || (exStyle & WS_EX_NOACTIVATE) != 0) {
        return false;
    }
    if ((exStyle & WS_EX_LAYERED) != 0) {
        if ((exStyle & WS_EX_TRANSPARENT) != 0) {
            return false;
        }
        BYTE alpha = 255;
        DWORD flags = 0;
        if (::GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) &&
            (flags & LWA_ALPHA) != 0 && alpha == 0) {
            return false;
        }
    }

    return true;
}

std::string FormatSuppressionDiagnostic(
    UserNotificationState qunsState,
    bool qunsSuppress,
    HWND fgHwnd,
    bool fgIsRealApp,
    std::uint64_t coverWindowId
) {
    std::ostringstream oss;
    oss << "quns=" << UserNotificationStateName(qunsState)
        << " qunsSuppress=" << (qunsSuppress ? 1 : 0)
        << " fg=0x" << std::hex << reinterpret_cast<std::uintptr_t>(fgHwnd) << std::dec
        << "('" << QueryWindowClassUtf8(fgHwnd) << "',realApp=" << (fgIsRealApp ? 1 : 0) << ")";
    if (coverWindowId != 0) {
        const HWND coverHwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(coverWindowId));
        oss << " coverHwnd=0x" << std::hex << coverWindowId << std::dec
            << "('" << QueryWindowClassUtf8(coverHwnd) << "')";
    }
    return oss.str();
}

struct EnumWindowsContext {
    HWND hostHwnd = nullptr;
    HWND foregroundHwnd = nullptr;
    HWND movingHwnd = nullptr;
    HWND prevMaximizedHwnd = nullptr;
    bool prevMaxSeenAboveDesktopShell = false;
    bool hitDesktopShell = false;
    std::vector<ObservedWindow>* outWindows = nullptr;
};

bool RectHasMinSize(const RECT& r) noexcept {
    return (r.right - r.left) >= 40 && (r.bottom - r.top) >= 40;
}

bool QueryReliableWindowBounds(HWND hwnd, bool isMaximized, RECT& outBounds) noexcept {
    RECT winRect{};
    const bool hasWinRect = (::GetWindowRect(hwnd, &winRect) != FALSE) && RectHasMinSize(winRect);

    RECT dwmRect{};
    const HRESULT hrDwm = ::DwmGetWindowAttribute(
        hwnd,
        DWMWA_EXTENDED_FRAME_BOUNDS,
        &dwmRect,
        sizeof(dwmRect)
    );
    const bool hasDwmRect = SUCCEEDED(hrDwm) && RectHasMinSize(dwmRect);

    if (hasDwmRect) {
        if (isMaximized && hasWinRect) {
            const LONG winW = winRect.right - winRect.left;
            const LONG winH = winRect.bottom - winRect.top;
            const LONG dwmW = dwmRect.right - dwmRect.left;
            const LONG dwmH = dwmRect.bottom - dwmRect.top;
            // During Win11 maximize/restore DWM transitions, DWMWA_EXTENDED_FRAME_BOUNDS can
            // momentarily lag behind user32 GetWindowRect and still report the pre-maximize rect.
            if (static_cast<double>(dwmW) < static_cast<double>(winW) * 0.85 ||
                static_cast<double>(dwmH) < static_cast<double>(winH) * 0.85) {
                outBounds = winRect;
                return true;
            }
        }
        outBounds = dwmRect;
        return true;
    }

    if (hasWinRect) {
        outBounds = winRect;
        return true;
    }
    return false;
}

std::string FormatRect(const RECT& r) {
    return "[" + std::to_string(r.left) + "," + std::to_string(r.top) + "," +
           std::to_string(r.right) + "," + std::to_string(r.bottom) + "]";
}

std::string DiagnoseWindowSnapshot(HWND hwnd, bool seenAboveDesktopShell, bool hitDesktopShell) {
    if (hwnd == nullptr) {
        return "prevMaxHwnd=0x0";
    }
    std::ostringstream oss;
    oss << "prevMaxHwnd=0x" << std::hex << reinterpret_cast<std::uintptr_t>(hwnd) << std::dec;
    if (!::IsWindow(hwnd)) {
        oss << " valid=0";
        return oss.str();
    }

    DWORD cloaked = 0;
    const HRESULT hrCloak = ::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    RECT dwmRect{};
    const HRESULT hrDwm = ::DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &dwmRect, sizeof(dwmRect));
    RECT winRect{};
    const bool gotWinRect = (::GetWindowRect(hwnd, &winRect) != FALSE);

    oss << " valid=1"
        << " visible=" << (::IsWindowVisible(hwnd) ? 1 : 0)
        << " iconic=" << (::IsIconic(hwnd) ? 1 : 0)
        << " zoomed=" << (::IsZoomed(hwnd) ? 1 : 0)
        << " cloaked=" << (SUCCEEDED(hrCloak) ? cloaked : 999u)
        << " aboveDesktop=" << (seenAboveDesktopShell ? 1 : 0)
        << " hitDesktop=" << (hitDesktopShell ? 1 : 0)
        << " dwm=" << (SUCCEEDED(hrDwm) ? FormatRect(dwmRect) : std::string("ERR"))
        << " win=" << (gotWinRect ? FormatRect(winRect) : std::string("ERR"));
    return oss.str();
}

const char* WinEventName(DWORD event) noexcept {
    switch (event) {
        case EVENT_SYSTEM_FOREGROUND: return "FOREGROUND";
        case EVENT_SYSTEM_MOVESIZESTART: return "MOVESIZESTART";
        case EVENT_SYSTEM_MOVESIZEEND: return "MOVESIZEEND";
        case EVENT_SYSTEM_MINIMIZESTART: return "MINIMIZESTART";
        case EVENT_SYSTEM_MINIMIZEEND: return "MINIMIZEEND";
        case EVENT_SYSTEM_DESKTOPSWITCH: return "DESKTOPSWITCH";
        case EVENT_OBJECT_DESTROY: return "DESTROY";
        case EVENT_OBJECT_SHOW: return "SHOW";
        case EVENT_OBJECT_HIDE: return "HIDE";
        case EVENT_OBJECT_REORDER: return "REORDER";
        case EVENT_OBJECT_LOCATIONCHANGE: return "LOCATIONCHANGE";
        case EVENT_OBJECT_CLOAKED: return "CLOAKED";
        case EVENT_OBJECT_UNCLOAKED: return "UNCLOAKED";
        default: return "WINEVENT";
    }
}

BOOL CALLBACK EnumTopLevelWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumWindowsContext*>(lParam);
    if (ctx == nullptr || ctx->outWindows == nullptr || hwnd == nullptr) {
        return TRUE;
    }
    if (hwnd == ctx->hostHwnd) {
        return TRUE;
    }

    if (hwnd == ctx->prevMaximizedHwnd) {
        ctx->prevMaxSeenAboveDesktopShell = true;
    }

    DWORD pid = 0;
    ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) {
        return TRUE;
    }

    wchar_t classBuf[128]{};
    const int classLen = ::GetClassNameW(hwnd, classBuf, static_cast<int>(std::size(classBuf)));
    const std::wstring_view className(classBuf, classLen > 0 ? static_cast<std::size_t>(classLen) : 0u);

    // Stop Z-Order traversal upon reaching the desktop shell layer (Progman / WorkerW with SHELLDLL_DefView).
    // Windows behind this layer are hidden by Show Desktop (Win+D) or are live wallpaper renderers.
    if (IsDesktopShellHost(hwnd, className)) {
        ctx->hitDesktopShell = true;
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

    const bool isMaximized = (::IsZoomed(hwnd) != FALSE);
    RECT bounds{};
    if (!QueryReliableWindowBounds(hwnd, isMaximized, bounds)) {
        return TRUE;
    }

    ObservedWindow item{};
    item.id = reinterpret_cast<std::uint64_t>(hwnd);
    item.bounds = RectI{bounds.left, bounds.top, bounds.right, bounds.bottom};
    item.isMaximized = isMaximized;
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
        out = c.hasDualSplit ? "Maximized(dualSplit)" : "Maximized";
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
    UINT_PTR settleTimerId,
    const TaskbarMetrics& initialMetrics,
    ClassificationCallback onClassification,
    TaskbarLocationCallback onTaskbarLocationChanged
) {
    Stop();

    hostHwnd_ = hostHwnd;
    taskbarHwnd_ = initialMetrics.hwnd;
    coalesceTimerId_ = coalesceTimerId;
    decayTimerId_ = decayTimerId;
    settleTimerId_ = settleTimerId;
    geometry_ = TaskbarTracker::ToGeometry(initialMetrics);
    onClassification_ = std::move(onClassification);
    onTaskbarLocationChanged_ = std::move(onTaskbarLocationChanged);
    startTime_ = std::chrono::steady_clock::now();
    lastScanTime_ = startTime_ - std::chrono::seconds(1);
    velocityTracker_.Clear();
    stabilizer_.Reset();
    hasPublishedOnce_ = false;
    lastQunsQueryFailed_ = false;
    loggedIgnoredQuns_ = false;
    lastIgnoredQunsState_ = UserNotificationState::Unknown;
    movingHwnd_ = nullptr;
    pendingDropDiag_.clear();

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
        {EVENT_OBJECT_DESTROY, EVENT_OBJECT_REORDER, "DESTROY/SHOW/HIDE/REORDER"},
        {EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, "LOCATIONCHANGE"},
        {EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED, "CLOAKED/UNCLOAKED"}
    }};

    std::size_t installed = 0;
    for (std::size_t i = 0; i < kRanges.size(); ++i) {
        // Omit WINEVENT_SKIPOWNPROCESS so Tintide's own top-level Settings window
        // triggers dipping, snapping, maximize, and pigment sampling just like other apps.
        // Hidden hostHwnd_ is filtered explicitly and TrayMenu is filtered via WS_EX_TOOLWINDOW.
        HWINEVENTHOOK h = ::SetWinEventHook(
            kRanges[i].minEvent,
            kRanges[i].maxEvent,
            nullptr,
            &WindowSensor::WinEventProc,
            0,
            0,
            WINEVENT_OUTOFCONTEXT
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

    ScanNow("INITIAL");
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
        CancelSettleTimer();
    }

    for (auto& hook : hooks_) {
        hook.Reset();
    }
    if (gActiveWindowSensor == this) {
        gActiveWindowSensor = nullptr;
    }

    velocityTracker_.Clear();
    stabilizer_.Reset();
    lastQunsQueryFailed_ = false;
    loggedIgnoredQuns_ = false;
    lastIgnoredQunsState_ = UserNotificationState::Unknown;
    movingHwnd_ = nullptr;
    pendingDropDiag_.clear();
    hostHwnd_ = nullptr;
    taskbarHwnd_ = nullptr;
    onClassification_ = nullptr;
    onTaskbarLocationChanged_ = nullptr;
}

void WindowSensor::UpdateTaskbarMetrics(const TaskbarMetrics& metrics) {
    taskbarHwnd_ = metrics.hwnd;
    geometry_ = TaskbarTracker::ToGeometry(metrics);
    ScanNow("TASKBAR_METRICS");
}

void WindowSensor::UpdateOptions(const WindowClassifierOptions& options) {
    if (options_ == options) {
        return;
    }
    options_ = options;
    if (hostHwnd_ != nullptr) {
        ScanNow("OPTIONS");
    }
}

void WindowSensor::HandleTimer(UINT_PTR timerId) {
    if (timerId == coalesceTimerId_) {
        if (hostHwnd_ != nullptr) {
            ::KillTimer(hostHwnd_, coalesceTimerId_);
        }
        coalesceTimerArmed_ = false;
        ScanNow("COALESCE");
        return;
    }

    if (timerId == decayTimerId_) {
        ScanNow("VELOCITY_DECAY");
        return;
    }

    if (timerId == settleTimerId_) {
        const int firedStage = settleStage_;
        CancelSettleTimer();
        if (firedStage == 1) {
            // Follow up with a single post-animation settle check (~200ms) so DWM maximize/restore
            // animations that emit no completion WinEvent always converge cleanly, then stop ticking.
            ScheduleSettleTimer(kLongSettleTimerMs, 2);
            ScanNow("SETTLE_SHORT");
        } else {
            ScanNow("SETTLE_LONG");
        }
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
        ScanNow("MOVESIZESTART");
        return;
    }
    if (event == EVENT_SYSTEM_MOVESIZEEND) {
        if (movingHwnd_ == hwnd) {
            movingHwnd_ = nullptr;
        }
        ScanNow("MOVESIZEEND");
        ScheduleSettleTimer(kShortSettleTimerMs, 1);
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
            ScanNow("LOCATIONCHANGE");
        } else {
            ArmCoalesceTimer();
        }
        return;
    }

    if (event == EVENT_OBJECT_REORDER) {
        // Only respond to top-level / desktop Z-order reorders, ignoring internal child-control reorders.
        if (hwnd != ::GetDesktopWindow() && ::GetAncestor(hwnd, GA_ROOT) != hwnd) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        const double elapsedMs = std::chrono::duration<double, std::milli>(now - lastScanTime_).count();
        if (elapsedMs >= kMinDragScanIntervalMs) {
            ScanNow("REORDER");
        } else {
            ArmCoalesceTimer();
        }
        return;
    }

    if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_HIDE) {
        if (::GetAncestor(hwnd, GA_ROOT) != hwnd) {
            return;
        }
    }

    // Discrete window lifecycle/focus transitions: coalesce slightly if a burst is already happening,
    // otherwise scan immediately for instant visual responsiveness, and schedule post-transition settle.
    const auto now = std::chrono::steady_clock::now();
    const double elapsedMs = std::chrono::duration<double, std::milli>(now - lastScanTime_).count();
    if (elapsedMs >= 4.0) {
        ScanNow(WinEventName(event));
    } else {
        ArmCoalesceTimer();
    }
    if (movingHwnd_ == nullptr) {
        ScheduleSettleTimer(kShortSettleTimerMs, 1);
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

void WindowSensor::ScheduleSettleTimer(UINT delayMs, int nextStage) {
    if (hostHwnd_ == nullptr || settleTimerId_ == 0) {
        return;
    }
    // Never replace a sooner stage-1 confirm/short-settle timer with a slower timer.
    if (settleStage_ == 1 && nextStage == 1 && activeSettleDelayMs_ > 0 && delayMs >= activeSettleDelayMs_) {
        return;
    }
    if (::SetTimer(hostHwnd_, settleTimerId_, delayMs, nullptr) != 0) {
        settleStage_ = nextStage;
        activeSettleDelayMs_ = delayMs;
    }
}

void WindowSensor::CancelSettleTimer() {
    if (hostHwnd_ != nullptr && settleStage_ != 0 && settleTimerId_ != 0) {
        ::KillTimer(hostHwnd_, settleTimerId_);
    }
    settleStage_ = 0;
    activeSettleDelayMs_ = 0;
}

double WindowSensor::NowSeconds() const noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime_).count();
}

void WindowSensor::ScanNow(const char* trigger) {
    const char* safeTrigger = (trigger != nullptr) ? trigger : "UNKNOWN";
    lastScanTime_ = std::chrono::steady_clock::now();

    // Defensively clear movingHwnd_ if MOVESIZEEND was missed (e.g. window maximized/minimized/closed).
    if (movingHwnd_ != nullptr &&
        (!::IsWindow(movingHwnd_) || !::IsWindowVisible(movingHwnd_) ||
         ::IsIconic(movingHwnd_) || ::IsZoomed(movingHwnd_))) {
        movingHwnd_ = nullptr;
    }

    const HWND prevMaxHwnd = reinterpret_cast<HWND>(
        static_cast<std::uintptr_t>(lastClassification_.primaryMaximizedWindowId)
    );

    std::vector<ObservedWindow> observed;
    observed.reserve(24);

    EnumWindowsContext enumCtx{};
    enumCtx.hostHwnd = hostHwnd_;
    enumCtx.foregroundHwnd = ::GetForegroundWindow();
    enumCtx.movingHwnd = movingHwnd_;
    enumCtx.prevMaximizedHwnd = prevMaxHwnd;
    enumCtx.outWindows = &observed;

    ::EnumWindows(&EnumTopLevelWindowsProc, reinterpret_cast<LPARAM>(&enumCtx));

    HRESULT hrQuns = S_OK;
    const UserNotificationState qunsState = QueryUserNotificationStateSafe(hrQuns);
    if (FAILED(hrQuns)) {
        if (!lastQunsQueryFailed_) {
            LogWarn(
                "WindowSensor",
                "SHQueryUserNotificationState failed: " + Logger::FormatHResult(hrQuns)
            );
            lastQunsQueryFailed_ = true;
        }
    } else {
        lastQunsQueryFailed_ = false;
    }

    const bool fgIsRealApp = IsRealForegroundAppWindow(enumCtx.foregroundHwnd, hostHwnd_);
    const bool qunsFullscreen = ShouldSuppressForUserNotification(qunsState, fgIsRealApp);
    const double nowSec = NowSeconds();
    const DesktopClassification raw = EvaluateDesktopWindows(
        observed,
        geometry_,
        velocityTracker_,
        nowSec,
        qunsFullscreen,
        options_
    );

    const bool ignoredPotentiallyFalseQuns =
        !raw.isSuppressed &&
        (qunsState == UserNotificationState::Busy || qunsState == UserNotificationState::RunningD3DFullScreen);
    if (ignoredPotentiallyFalseQuns) {
        if (!loggedIgnoredQuns_ || lastIgnoredQunsState_ != qunsState) {
            LogDebug(
                "WindowSensor",
                "Ignored non-authoritative " +
                    FormatSuppressionDiagnostic(qunsState, qunsFullscreen, enumCtx.foregroundHwnd, fgIsRealApp, 0)
            );
            loggedIgnoredQuns_ = true;
            lastIgnoredQunsState_ = qunsState;
        }
    } else {
        loggedIgnoredQuns_ = false;
        lastIgnoredQunsState_ = UserNotificationState::Unknown;
    }

    UpdateDecayTimer(raw.hasActiveVelocity);

    const StabilizedClassification stab = stabilizer_.Update(raw, nowSec, movingHwnd_ != nullptr);
    if (stab.pendingDropStarted) {
        pendingDropDiag_ = std::string("trigger=") + safeTrigger + ", " +
            DiagnoseWindowSnapshot(prevMaxHwnd, enumCtx.prevMaxSeenAboveDesktopShell, enumCtx.hitDesktopShell);
    }
    if (stab.glitchAbsorbed) {
        LogDebug(
            "WindowSensor",
            "Absorbed transient Maximized -> Desktop glitch (" + pendingDropDiag_ +
                "; recovered via " + safeTrigger + ")"
        );
        pendingDropDiag_.clear();
    }
    if (stab.needsConfirmTimer) {
        ScheduleSettleTimer(static_cast<UINT>(stab.confirmDelayMs), 1);
        return;
    }
    if (!stab.shouldPublish) {
        return;
    }

    const DesktopClassification& current = stab.published;
    const bool stateChanged =
        !hasPublishedOnce_ ||
        current.isSuppressed != lastClassification_.isSuppressed ||
        current.hasMaximizedWindow != lastClassification_.hasMaximizedWindow ||
        current.hasDualSplit != lastClassification_.hasDualSplit ||
        current.snappedSpanCount != lastClassification_.snappedSpanCount ||
        current.dippedWindows.size() != lastClassification_.dippedWindows.size();

    if (stateChanged) {
        std::string msg = "Desktop state: ";
        msg += hasPublishedOnce_ ? (DescribeClassification(lastClassification_) + " -> ") : std::string("Initial -> ");
        msg += DescribeClassification(current);
        msg += " (trigger=";
        msg += safeTrigger;
        if (current.isSuppressed || (hasPublishedOnce_ && lastClassification_.isSuppressed)) {
            msg += ", ";
            msg += FormatSuppressionDiagnostic(
                qunsState,
                qunsFullscreen,
                enumCtx.foregroundHwnd,
                fgIsRealApp,
                current.fullscreenCoverWindowId
            );
        }
        if (hasPublishedOnce_ && lastClassification_.hasMaximizedWindow && !current.hasMaximizedWindow &&
            !current.isSuppressed && prevMaxHwnd != nullptr) {
            msg += ", ";
            msg += DiagnoseWindowSnapshot(prevMaxHwnd, enumCtx.prevMaxSeenAboveDesktopShell, enumCtx.hitDesktopShell);
        }
        msg += ")";
        LogDebug("WindowSensor", msg);
        pendingDropDiag_.clear();

        // Any real discrete state transition schedules a short + long post-transition settle re-scan
        // (only if not already triggered by SETTLE_LONG, preventing any perpetual loop).
        if (std::string_view(safeTrigger) != "SETTLE_LONG" && movingHwnd_ == nullptr) {
            ScheduleSettleTimer(kShortSettleTimerMs, 1);
        }
    }

    lastClassification_ = current;
    hasPublishedOnce_ = true;

    if (onClassification_) {
        onClassification_(lastClassification_);
    }
}

} // namespace tintide::sensors
