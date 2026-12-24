#pragma once

#include "core/types.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace tintide {

struct SurfaceSpec {
    std::uint32_t widthPx = 1920;
    std::uint32_t heightPx = 60;
    float logicalWidth = 1536.0f;
    float logicalHeight = 48.0f;
};

struct TaskbarSurfaceSpec {
    std::uint64_t taskbarKey = 0;
    bool isPrimary = false;
    SurfaceSpec spec{};
};

struct MonitorSnapshot {
    std::uint64_t taskbarKey = 0;
    bool isPrimary = false;
    DesktopSnapshot snapshot{};
};

// Lightweight thread-safe snapshot bridge between the UI/sensor main thread
// (single writer) and the dedicated render thread (single reader).
// Publishing never waits on GPU Present() or DwmFlush().
class SnapshotChannel {
public:
    SnapshotChannel() = default;
    ~SnapshotChannel() = default;

    SnapshotChannel(const SnapshotChannel&) = delete;
    SnapshotChannel& operator=(const SnapshotChannel&) = delete;

    void SetWakeCallback(std::function<void()> callback) {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        wakeCallback_ = std::move(callback);
    }

    void PublishSnapshot(DesktopSnapshot snapshot) {
        {
            std::lock_guard<std::mutex> lock(snapshotMutex_);
            latestSnapshot_ = std::move(snapshot);
        }
        snapshotGen_.fetch_add(1, std::memory_order_release);
        NotifyWake();
    }

    bool PollSnapshot(std::uint64_t& inOutGeneration, DesktopSnapshot& outSnapshot) const {
        const std::uint64_t currentGen = snapshotGen_.load(std::memory_order_acquire);
        if (currentGen == inOutGeneration) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(snapshotMutex_);
            outSnapshot = latestSnapshot_;
        }
        inOutGeneration = currentGen;
        return true;
    }

    [[nodiscard]] DesktopSnapshot CurrentSnapshot() const {
        std::lock_guard<std::mutex> lock(snapshotMutex_);
        return latestSnapshot_;
    }

    void PublishMonitorSnapshots(std::vector<MonitorSnapshot> snapshots) {
        {
            std::lock_guard<std::mutex> lock(snapshotMutex_);
            if (!snapshots.empty()) {
                const MonitorSnapshot* primary = &snapshots.front();
                for (const auto& s : snapshots) {
                    if (s.isPrimary) {
                        primary = &s;
                        break;
                    }
                }
                latestSnapshot_ = primary->snapshot;
            }
            latestMonitorSnapshots_ = std::move(snapshots);
        }
        snapshotGen_.fetch_add(1, std::memory_order_release);
        monitorSnapshotsGen_.fetch_add(1, std::memory_order_release);
        NotifyWake();
    }

    bool PollMonitorSnapshots(
        std::uint64_t& inOutGeneration,
        std::vector<MonitorSnapshot>& outSnapshots
    ) const {
        const std::uint64_t currentGen = monitorSnapshotsGen_.load(std::memory_order_acquire);
        if (currentGen == inOutGeneration) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(snapshotMutex_);
            outSnapshots = latestMonitorSnapshots_;
        }
        inOutGeneration = currentGen;
        return true;
    }

    [[nodiscard]] std::vector<MonitorSnapshot> CurrentMonitorSnapshots() const {
        std::lock_guard<std::mutex> lock(snapshotMutex_);
        return latestMonitorSnapshots_;
    }

    void PublishSurfaceSpec(const SurfaceSpec& spec) {
        {
            std::lock_guard<std::mutex> lock(surfaceMutex_);
            latestSurface_ = spec;
        }
        surfaceGen_.fetch_add(1, std::memory_order_release);
        NotifyWake();
    }

    bool PollSurfaceSpec(std::uint64_t& inOutGeneration, SurfaceSpec& outSpec) const {
        const std::uint64_t currentGen = surfaceGen_.load(std::memory_order_acquire);
        if (currentGen == inOutGeneration) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(surfaceMutex_);
            outSpec = latestSurface_;
        }
        inOutGeneration = currentGen;
        return true;
    }

    void PublishSurfaceSpecs(std::vector<TaskbarSurfaceSpec> specs) {
        {
            std::lock_guard<std::mutex> lock(surfaceMutex_);
            if (!specs.empty()) {
                latestSurface_ = specs.front().spec;
            }
            latestSurfaceSpecs_ = std::move(specs);
        }
        surfaceSpecsGen_.fetch_add(1, std::memory_order_release);
        NotifyWake();
    }

    bool PollSurfaceSpecs(std::uint64_t& inOutGeneration, std::vector<TaskbarSurfaceSpec>& outSpecs) const {
        const std::uint64_t currentGen = surfaceSpecsGen_.load(std::memory_order_acquire);
        if (currentGen == inOutGeneration) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(surfaceMutex_);
            outSpecs = latestSurfaceSpecs_;
        }
        inOutGeneration = currentGen;
        return true;
    }

private:
    void NotifyWake() const {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> lock(wakeMutex_);
            cb = wakeCallback_;
        }
        if (cb) {
            cb();
        }
    }

    mutable std::mutex snapshotMutex_;
    DesktopSnapshot latestSnapshot_{};
    std::vector<MonitorSnapshot> latestMonitorSnapshots_;
    std::atomic<std::uint64_t> snapshotGen_{0};
    std::atomic<std::uint64_t> monitorSnapshotsGen_{0};

    mutable std::mutex surfaceMutex_;
    SurfaceSpec latestSurface_{};
    std::vector<TaskbarSurfaceSpec> latestSurfaceSpecs_;
    std::atomic<std::uint64_t> surfaceGen_{0};
    std::atomic<std::uint64_t> surfaceSpecsGen_{0};

    mutable std::mutex wakeMutex_;
    std::function<void()> wakeCallback_;
};

} // namespace tintide
