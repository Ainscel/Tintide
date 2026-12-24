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
        << (m.isPrimary ? " [Primary]" : " [Secondary]")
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

bool TaskbarTracker::QueryTaskbarByHwnd(HWND hwnd, bool isPrimary, TaskbarMetrics& outMetrics) {
    if (hwnd == nullptr || !::IsWindow(hwnd)) {
        return false;
    }

    DWORD explorerPid = 0;
    ::GetWindowThreadProcessId(hwnd, &explorerPid);
    if (explorerPid == 0) {
        return false;
    }

    RECT rect{};
    if (!::GetWindowRect(hwnd, &rect)) {
        LogWarn(
            "TaskbarTracker",
            std::string("GetWindowRect(") + (isPrimary ? "Shell_TrayWnd" : "Shell_SecondaryTrayWnd") +
                ") failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }

    const LONG rawW = rect.right - rect.left;
    const LONG rawH = rect.bottom - rect.top;
    if (!isPrimary && (rawW <= 1 || rawH <= 1)) {
        return false;
    }

    const UINT dpi = ::GetDpiForWindow(hwnd);
    const std::uint32_t safeDpi = (dpi > 0) ? dpi : 96u;
    const float scale = static_cast<float>(safeDpi) / 96.0f;
    const std::uint32_t widthPx = static_cast<std::uint32_t>(std::max<LONG>(1, rawW));
    const std::uint32_t heightPx = static_cast<std::uint32_t>(std::max<LONG>(1, rawH));

    HMONITOR mon = ::MonitorFromWindow(hwnd, isPrimary ? MONITOR_DEFAULTTOPRIMARY : MONITOR_DEFAULTTONEAREST);
    RECT monitorRect{rect.left, rect.top, rect.right, rect.bottom};
    RECT workAreaRect{rect.left, rect.top, rect.right, rect.top};

    if (mon != nullptr) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (::GetMonitorInfoW(mon, &mi)) {
            monitorRect = mi.rcMonitor;
            workAreaRect = mi.rcWork;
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

    outMetrics.hwnd = hwnd;
    outMetrics.monitor = mon;
    outMetrics.explorerPid = explorerPid;
    outMetrics.isPrimary = isPrimary;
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

bool TaskbarTracker::QueryPrimaryTaskbar(TaskbarMetrics& outMetrics) {
    HWND shellTrayWnd = ::FindWindowW(L"Shell_TrayWnd", nullptr);
    if (shellTrayWnd == nullptr) {
        return false;
    }
    return QueryTaskbarByHwnd(shellTrayWnd, true, outMetrics);
}

bool TaskbarTracker::QueryAllTaskbars(std::vector<TaskbarMetrics>& outTaskbars) {
    outTaskbars.clear();
    TaskbarMetrics primary{};
    if (!QueryPrimaryTaskbar(primary)) {
        return false;
    }
    outTaskbars.push_back(primary);

    struct SecondaryEnumCtx {
        unsigned long explorerPid = 0;
        std::vector<TaskbarMetrics> secondaries;
    } ctx{primary.explorerPid, {}};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL {
            auto* c = reinterpret_cast<SecondaryEnumCtx*>(lParam);
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            if (pid != c->explorerPid) {
                return TRUE;
            }
            if (!::IsWindowVisible(hwnd)) {
                return TRUE;
            }
            wchar_t cls[64]{};
            if (::GetClassNameW(hwnd, cls, 64) <= 0) {
                return TRUE;
            }
            if (std::wstring_view(cls) != L"Shell_SecondaryTrayWnd") {
                return TRUE;
            }
            TaskbarMetrics sec{};
            if (QueryTaskbarByHwnd(hwnd, false, sec)) {
                c->secondaries.push_back(sec);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx)
    );

    std::sort(
        ctx.secondaries.begin(),
        ctx.secondaries.end(),
        [](const TaskbarMetrics& a, const TaskbarMetrics& b) {
            return a.TaskbarKey() < b.TaskbarKey();
        }
    );

    for (const auto& sec : ctx.secondaries) {
        outTaskbars.push_back(sec);
    }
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

std::vector<TaskbarSurfaceSpec> TaskbarTracker::ToSurfaceSpecs(const std::vector<TaskbarMetrics>& taskbars) {
    std::vector<TaskbarSurfaceSpec> specs;
    specs.reserve(taskbars.size());
    for (const auto& m : taskbars) {
        specs.push_back(TaskbarSurfaceSpec{
            m.TaskbarKey(),
            m.isPrimary,
            ToSurfaceSpec(m)
        });
    }
    return specs;
}

bool TaskbarTracker::Initialize() {
    std::vector<TaskbarMetrics> queried;
    if (!QueryAllTaskbars(queried) || queried.empty()) {
        LogError("TaskbarTracker", "Primary taskbar (Shell_TrayWnd) not found during Initialize.");
        hasMetrics_ = false;
        allMetrics_.clear();
        return false;
    }
    allMetrics_ = std::move(queried);
    metrics_ = allMetrics_.front();
    hasMetrics_ = true;
    LogInfo("TaskbarTracker", "Initialized " + std::to_string(allMetrics_.size()) + " active taskbar(s).");
    for (const auto& m : allMetrics_) {
        LogMetrics("Taskbar initialized:", m);
    }
    return true;
}

bool TaskbarTracker::Refresh(bool& outSizeOrDpiChanged, bool& outExplorerChanged) {
    bool ignoredTopologyChanged = false;
    return Refresh(outSizeOrDpiChanged, outExplorerChanged, ignoredTopologyChanged);
}

bool TaskbarTracker::Refresh(
    bool& outSizeOrDpiChanged,
    bool& outExplorerChanged,
    bool& outTopologyChanged,
    bool* outRectChanged,
    bool* outMonitorSwapped
) {
    outSizeOrDpiChanged = false;
    outExplorerChanged = false;
    outTopologyChanged = false;
    if (outRectChanged != nullptr) {
        *outRectChanged = false;
    }
    if (outMonitorSwapped != nullptr) {
        *outMonitorSwapped = false;
    }

    std::vector<TaskbarMetrics> queried;
    if (!QueryAllTaskbars(queried) || queried.empty()) {
        return false;
    }

    if (!hasMetrics_) {
        allMetrics_ = std::move(queried);
        metrics_ = allMetrics_.front();
        hasMetrics_ = true;
        outSizeOrDpiChanged = true;
        outExplorerChanged = true;
        outTopologyChanged = true;
        if (outRectChanged != nullptr) {
            *outRectChanged = true;
        }
        for (const auto& m : allMetrics_) {
            LogMetrics("Taskbar acquired:", m);
        }
        return true;
    }

    const TaskbarMetrics& nextPrimary = queried.front();
    const bool explorerChanged =
        (nextPrimary.explorerPid != metrics_.explorerPid) ||
        (nextPrimary.hwnd != metrics_.hwnd);

    bool topologyChanged = (queried.size() != allMetrics_.size());
    bool sizeOrDpiChanged = false;
    bool rectChanged = false;
    bool monitorSwapped = (!explorerChanged && nextPrimary.monitor != metrics_.monitor);

    // Detect if any surviving taskbar HWND moved to a different physical HMONITOR (e.g., primary swap).
    if (!monitorSwapped) {
        for (const auto& nxt : queried) {
            for (const auto& cur : allMetrics_) {
                if (cur.TaskbarKey() == nxt.TaskbarKey()) {
                    if (cur.monitor != nxt.monitor) {
                        monitorSwapped = true;
                    }
                    break;
                }
            }
            if (monitorSwapped) {
                break;
            }
        }
    }

    if (!topologyChanged) {
        for (std::size_t i = 0; i < queried.size(); ++i) {
            const auto& cur = allMetrics_[i];
            const auto& nxt = queried[i];
            if (cur.TaskbarKey() != nxt.TaskbarKey() || cur.isPrimary != nxt.isPrimary) {
                topologyChanged = true;
                break;
            }
            if (cur.widthPx != nxt.widthPx || cur.heightPx != nxt.heightPx || cur.dpi != nxt.dpi) {
                sizeOrDpiChanged = true;
            }
            if (!RectsEqual(cur.physicalRect, nxt.physicalRect) ||
                !RectsEqual(cur.monitorRect, nxt.monitorRect) ||
                !RectsEqual(cur.workAreaRect, nxt.workAreaRect)) {
                rectChanged = true;
            }
        }
    } else {
        sizeOrDpiChanged = true;
        rectChanged = true;
    }

    allMetrics_ = std::move(queried);
    metrics_ = allMetrics_.front();
    outSizeOrDpiChanged = sizeOrDpiChanged;
    outExplorerChanged = explorerChanged;
    outTopologyChanged = topologyChanged;
    if (outRectChanged != nullptr) {
        *outRectChanged = rectChanged;
    }
    if (outMonitorSwapped != nullptr) {
        *outMonitorSwapped = monitorSwapped;
    }

    if (explorerChanged || topologyChanged || sizeOrDpiChanged || rectChanged || monitorSwapped) {
        LogInfo(
            "TaskbarTracker",
            "Taskbar topology/metrics updated (count=" + std::to_string(allMetrics_.size()) +
                ", explorerChanged=" + (explorerChanged ? "true" : "false") +
                ", topologyChanged=" + (topologyChanged ? "true" : "false") +
                ", sizeOrDpiChanged=" + (sizeOrDpiChanged ? "true" : "false") +
                ", monitorSwapped=" + (monitorSwapped ? "true" : "false") + ")."
        );
        for (const auto& m : allMetrics_) {
            LogMetrics("Taskbar active:", m);
        }
    }
    return true;
}

} // namespace tintide
