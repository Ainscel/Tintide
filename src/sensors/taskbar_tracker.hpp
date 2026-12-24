#pragma once

#include "core/raii.hpp"
#include "core/snapshot_channel.hpp"
#include "sensors/window_classifier.hpp"

#include <cstdint>
#include <vector>

namespace tintide {

struct TaskbarMetrics {
    HWND hwnd = nullptr;
    HMONITOR monitor = nullptr;
    unsigned long explorerPid = 0;
    bool isPrimary = false;
    RECT physicalRect{};
    RECT monitorRect{};
    RECT workAreaRect{};
    std::uint32_t widthPx = 1920;
    std::uint32_t heightPx = 60;
    std::uint32_t dpi = 120;
    float dpiScale = 1.25f;
    float logicalWidth = 1536.0f;
    float logicalHeight = 48.0f;

    [[nodiscard]] std::uint64_t TaskbarKey() const noexcept {
        return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hwnd));
    }
};

class TaskbarTracker {
public:
    TaskbarTracker() = default;
    ~TaskbarTracker() = default;

    static bool QueryPrimaryTaskbar(TaskbarMetrics& outMetrics);
    static bool QueryAllTaskbars(std::vector<TaskbarMetrics>& outTaskbars);
    static sensors::TaskbarGeometry ToGeometry(const TaskbarMetrics& metrics) noexcept;
    static SurfaceSpec ToSurfaceSpec(const TaskbarMetrics& metrics) noexcept;
    static std::vector<TaskbarSurfaceSpec> ToSurfaceSpecs(const std::vector<TaskbarMetrics>& taskbars);

    bool Initialize();
    bool Refresh(bool& outSizeOrDpiChanged, bool& outExplorerChanged);
    bool Refresh(
        bool& outSizeOrDpiChanged,
        bool& outExplorerChanged,
        bool& outTopologyChanged,
        bool* outRectChanged = nullptr,
        bool* outMonitorSwapped = nullptr
    );

    [[nodiscard]] const TaskbarMetrics& CurrentMetrics() const noexcept { return metrics_; }
    [[nodiscard]] const std::vector<TaskbarMetrics>& AllMetrics() const noexcept { return allMetrics_; }
    [[nodiscard]] bool HasValidMetrics() const noexcept { return hasMetrics_; }

private:
    static bool QueryTaskbarByHwnd(HWND hwnd, bool isPrimary, TaskbarMetrics& outMetrics);
    static bool RectsEqual(const RECT& a, const RECT& b) noexcept;
    static void LogMetrics(const char* prefix, const TaskbarMetrics& metrics);

    TaskbarMetrics metrics_{};
    std::vector<TaskbarMetrics> allMetrics_;
    bool hasMetrics_ = false;
};

} // namespace tintide
