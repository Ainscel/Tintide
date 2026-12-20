#include "sensors/taskbar_tracker.hpp"

#include "core/logger.hpp"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace tintide {

bool TaskbarTracker::RectsEqual(const RECT& a, const RECT& b) noexcept {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

void TaskbarTracker::LogMetrics(const char* prefix, const TaskbarMetrics& m) {
    std::ostringstream oss;
    oss << prefix
        << " HWND=0x" << std::hex << reinterpret_cast<std::uintptr_t>(m.hwnd) << std::dec
        << " explorerPid=" << m.explorerPid
        << " rect=[" << m.physicalRect.left << "," << m.physicalRect.top
        << "," << m.physicalRect.right << "," << m.physicalRect.bottom << "]"
        << " monitor=[" << m.monitorRect.left << "," << m.monitorRect.top
        << "," << m.monitorRect.right << "," << m.monitorRect.bottom << "]"
        << " work=[" << m.workAreaRect.left << "," << m.workAreaRect.top
        << "," << m.workAreaRect.right << "," << m.workAreaRect.bottom << "]"
        << " phys=" << m.widthPx << "x" << m.heightPx
        << " logical=" << std::fixed << std::setprecision(1) << m.logicalWidth << "x" << m.logicalHeight
        << " dpi=" << m.dpi << " (" << (m.dpi * 100u / 96u) << "%)";
    LogInfo("TaskbarTracker", oss.str());
}

bool TaskbarTracker::QueryPrimaryTaskbar(TaskbarMetrics& outMetrics) {
    HWND shellTrayWnd = ::FindWindowW(L"Shell_TrayWnd", nullptr);
    if (shellTrayWnd == nullptr) {
        return false;
    }

    DWORD explorerPid = 0;
    ::GetWindowThreadProcessId(shellTrayWnd, &explorerPid);
    if (explorerPid == 0) {
        return false;
    }

    RECT rect{};
    if (!::GetWindowRect(shellTrayWnd, &rect)) {
        LogWarn(
            "TaskbarTracker",
            "GetWindowRect(Shell_TrayWnd) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }

    const UINT dpi = ::GetDpiForWindow(shellTrayWnd);
    const std::uint32_t safeDpi = (dpi > 0) ? dpi : 96u;
    const float scale = static_cast<float>(safeDpi) / 96.0f;
    const std::uint32_t widthPx = static_cast<std::uint32_t>(std::max<LONG>(1, rect.right - rect.left));
    const std::uint32_t heightPx = static_cast<std::uint32_t>(std::max<LONG>(1, rect.bottom - rect.top));

    HMONITOR mon = ::MonitorFromWindow(shellTrayWnd, MONITOR_DEFAULTTOPRIMARY);
    RECT monitorRect{0, 0, static_cast<LONG>(widthPx), rect.bottom};
    RECT workAreaRect{0, 0, static_cast<LONG>(widthPx), rect.top};

    if (mon != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(mon, &mi)) {
            monitorRect = mi.rcMonitor;
            workAreaRect = mi.rcWork;
            // Fallback guard if work area transiently equals monitor rect during Explorer startup.
            if (workAreaRect.bottom >= rect.bottom && rect.top > monitorRect.top) {
                workAreaRect.bottom = std::min(workAreaRect.bottom, rect.top);
            }
        } else {
            LogWarn(
                "TaskbarTracker",
                "GetMonitorInfoW failed: " + Logger::FormatWin32Error(::GetLastError())
            );
        }
    }

    outMetrics.hwnd = shellTrayWnd;
    outMetrics.monitor = mon;
    outMetrics.explorerPid = explorerPid;
    outMetrics.physicalRect = rect;
    outMetrics.monitorRect = monitorRect;
    outMetrics.workAreaRect = workAreaRect;
    outMetrics.widthPx = widthPx;
    outMetrics.heightPx = heightPx;
    outMetrics.dpi = safeDpi;
    outMetrics.dpiScale = scale;
    outMetrics.logicalWidth = static_cast<float>(widthPx) / scale;
    outMetrics.logicalHeight = static_cast<float>(heightPx) / scale;
    return true;
}

sensors::TaskbarGeometry TaskbarTracker::ToGeometry(const TaskbarMetrics& metrics) noexcept {
    sensors::TaskbarGeometry geom{};
    geom.taskbarRect = sensors::RectI{
        metrics.physicalRect.left,
        metrics.physicalRect.top,
        metrics.physicalRect.right,
        metrics.physicalRect.bottom
    };
    geom.monitorRect = sensors::RectI{
        metrics.monitorRect.left,
        metrics.monitorRect.top,
        metrics.monitorRect.right,
        metrics.monitorRect.bottom
    };
    geom.workAreaRect = sensors::RectI{
        metrics.workAreaRect.left,
        metrics.workAreaRect.top,
        metrics.workAreaRect.right,
        metrics.workAreaRect.bottom
    };
    geom.dpiScale = metrics.dpiScale > 0.5f ? metrics.dpiScale : 1.0f;
    return geom;
}

SurfaceSpec TaskbarTracker::ToSurfaceSpec(const TaskbarMetrics& metrics) noexcept {
    return SurfaceSpec{
        metrics.widthPx,
        metrics.heightPx,
        metrics.logicalWidth,
        metrics.logicalHeight
    };
}

bool TaskbarTracker::Initialize() {
    TaskbarMetrics queried{};
    if (!QueryPrimaryTaskbar(queried)) {
        LogError("TaskbarTracker", "Primary taskbar (Shell_TrayWnd) not found during Initialize.");
        hasMetrics_ = false;
        return false;
    }
    metrics_ = queried;
    hasMetrics_ = true;
    LogMetrics("Primary taskbar initialized:", metrics_);
    return true;
}

bool TaskbarTracker::Refresh(bool& outSizeOrDpiChanged, bool& outExplorerChanged) {
    outSizeOrDpiChanged = false;
    outExplorerChanged = false;

    TaskbarMetrics queried{};
    if (!QueryPrimaryTaskbar(queried)) {
        return false;
    }

    if (!hasMetrics_) {
        metrics_ = queried;
        hasMetrics_ = true;
        outSizeOrDpiChanged = true;
        outExplorerChanged = true;
        LogMetrics("Primary taskbar acquired:", metrics_);
        return true;
    }

    const bool explorerChanged = (queried.explorerPid != metrics_.explorerPid) || (queried.hwnd != metrics_.hwnd);
    const bool sizeOrDpiChanged =
        (queried.widthPx != metrics_.widthPx) ||
        (queried.heightPx != metrics_.heightPx) ||
        (queried.dpi != metrics_.dpi);
    const bool rectChanged =
        !RectsEqual(queried.physicalRect, metrics_.physicalRect) ||
        !RectsEqual(queried.monitorRect, metrics_.monitorRect) ||
        !RectsEqual(queried.workAreaRect, metrics_.workAreaRect);

    metrics_ = queried;
    outSizeOrDpiChanged = sizeOrDpiChanged;
    outExplorerChanged = explorerChanged;

    if (explorerChanged || sizeOrDpiChanged || rectChanged) {
        LogMetrics("Primary taskbar updated:", metrics_);
    }
    return true;
}

} // namespace tintide
