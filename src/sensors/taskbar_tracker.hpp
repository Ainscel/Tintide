#pragma once

#include "core/raii.hpp"
#include "core/snapshot_channel.hpp"
#include "sensors/window_classifier.hpp"

#include <cstdint>

namespace tintide {

struct TaskbarMetrics {
    HWND hwnd = nullptr;
    HMONITOR monitor = nullptr;
    unsigned long explorerPid = 0;
    RECT physicalRect{};
    RECT monitorRect{};
    RECT workAreaRect{};
    std::uint32_t widthPx = 1920;
    std::uint32_t heightPx = 60;
    std::uint32_t dpi = 120;
    float dpiScale = 1.25f;
    float logicalWidth = 1536.0f;
    float logicalHeight = 48.0f;
};

class TaskbarTracker {
public:
    TaskbarTracker() = default;
    ~TaskbarTracker() = default;

    static bool QueryPrimaryTaskbar(TaskbarMetrics& outMetrics);
    static sensors::TaskbarGeometry ToGeometry(const TaskbarMetrics& metrics) noexcept;
    static SurfaceSpec ToSurfaceSpec(const TaskbarMetrics& metrics) noexcept;

    bool Initialize();
    bool Refresh(bool& outSizeOrDpiChanged, bool& outExplorerChanged);

    [[nodiscard]] const TaskbarMetrics& CurrentMetrics() const noexcept { return metrics_; }
    [[nodiscard]] bool HasValidMetrics() const noexcept { return hasMetrics_; }

private:
    static bool RectsEqual(const RECT& a, const RECT& b) noexcept;
    static void LogMetrics(const char* prefix, const TaskbarMetrics& metrics);

    TaskbarMetrics metrics_{};
    bool hasMetrics_ = false;
};

} // namespace tintide
