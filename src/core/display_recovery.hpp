#pragma once

#include "core/snapshot_channel.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace tintide {

inline constexpr std::uint32_t kDxgiErrorDeviceRemoved = 0x887A0005u;
inline constexpr std::uint32_t kDxgiErrorDeviceReset = 0x887A0007u;
inline constexpr std::uint32_t kDxgiErrorDriverInternal = 0x887A0020u;

// Returns true if either physical backbuffer size OR logical DIP size (DPI scaling) changed.
[[nodiscard]] inline bool SurfaceSpecChanged(
    const SurfaceSpec& current,
    const SurfaceSpec& target,
    float logicalEps = 0.25f
) noexcept {
    if (current.widthPx != target.widthPx || current.heightPx != target.heightPx) {
        return true;
    }
    return std::fabs(current.logicalWidth - target.logicalWidth) > logicalEps ||
           std::fabs(current.logicalHeight - target.logicalHeight) > logicalEps;
}

[[nodiscard]] inline bool SurfaceSpecListChanged(
    const std::vector<TaskbarSurfaceSpec>& current,
    const std::vector<TaskbarSurfaceSpec>& target,
    float logicalEps = 0.25f
) noexcept {
    if (current.size() != target.size()) {
        return true;
    }
    for (std::size_t i = 0; i < current.size(); ++i) {
        if (current[i].taskbarKey != target[i].taskbarKey ||
            current[i].isPrimary != target[i].isPrimary ||
            SurfaceSpecChanged(current[i].spec, target[i].spec, logicalEps)) {
            return true;
        }
    }
    return false;
}

struct TopologyDiff {
    std::vector<std::uint64_t> addedKeys;
    std::vector<std::uint64_t> removedKeys;
    std::vector<std::uint64_t> resizedOrDpiChangedKeys;
    std::vector<std::uint64_t> unchangedKeys;
    bool primaryKeyChanged = false;

    [[nodiscard]] bool HasAnyChange() const noexcept {
        return !addedKeys.empty() ||
               !removedKeys.empty() ||
               !resizedOrDpiChangedKeys.empty() ||
               primaryKeyChanged;
    }
};

[[nodiscard]] inline TopologyDiff ComputeTopologyDiff(
    const std::vector<TaskbarSurfaceSpec>& previous,
    const std::vector<TaskbarSurfaceSpec>& current,
    float logicalEps = 0.25f
) {
    TopologyDiff diff{};

    std::uint64_t prevPrimaryKey = 0;
    for (const auto& p : previous) {
        if (p.isPrimary) {
            prevPrimaryKey = p.taskbarKey;
            break;
        }
    }
    std::uint64_t curPrimaryKey = 0;
    for (const auto& c : current) {
        if (c.isPrimary) {
            curPrimaryKey = c.taskbarKey;
            break;
        }
    }
    diff.primaryKeyChanged = (prevPrimaryKey != curPrimaryKey);

    for (const auto& p : previous) {
        bool stillExists = false;
        for (const auto& c : current) {
            if (c.taskbarKey == p.taskbarKey) {
                stillExists = true;
                break;
            }
        }
        if (!stillExists) {
            diff.removedKeys.push_back(p.taskbarKey);
        }
    }

    for (const auto& c : current) {
        const TaskbarSurfaceSpec* prevMatch = nullptr;
        for (const auto& p : previous) {
            if (p.taskbarKey == c.taskbarKey) {
                prevMatch = &p;
                break;
            }
        }
        if (prevMatch == nullptr) {
            diff.addedKeys.push_back(c.taskbarKey);
        } else if (SurfaceSpecChanged(prevMatch->spec, c.spec, logicalEps)) {
            diff.resizedOrDpiChangedKeys.push_back(c.taskbarKey);
        } else {
            diff.unchangedKeys.push_back(c.taskbarKey);
        }
    }

    return diff;
}

[[nodiscard]] inline bool IsDeviceLostHResult(long hr) noexcept {
    const auto code = static_cast<std::uint32_t>(hr);
    return code == kDxgiErrorDeviceRemoved ||
           code == kDxgiErrorDeviceReset ||
           code == kDxgiErrorDriverInternal;
}

// One-shot multi-stage delayed geometry re-verification scheduler.
// Windows 11 XAML taskbar (especially newly created Shell_SecondaryTrayWnd on hot-plug)
// often settles 100-2500 ms AFTER WM_DEVICECHANGE / WM_DISPLAYCHANGE / WM_DPICHANGED /
// SPI_SETWORKAREA / resume events. This scheduler runs a short finite sequence of one-shot
// timers (+80ms -> +300ms -> +900ms -> +1800ms) and disarms completely at rest (0 idle timers, 0 CPU).
class GeometrySettleScheduler {
public:
    static constexpr std::array<std::uint32_t, 4> kStageDelaysMs = {80u, 300u, 900u, 1800u};

    // Arms (or re-arms from stage 0) the settle sequence and returns the initial delay in ms.
    [[nodiscard]] std::uint32_t Trigger() noexcept {
        active_ = true;
        nextStageIndex_ = 1;
        completedSteps_ = 0;
        return kStageDelaysMs[0];
    }

    // Called when the currently armed settle timer fires.
    // Returns the next delay to arm, or std::nullopt when the sequence is complete.
    [[nodiscard]] std::optional<std::uint32_t> AdvanceOnTimer() noexcept {
        if (!active_) {
            return std::nullopt;
        }
        ++completedSteps_;
        if (nextStageIndex_ >= kStageDelaysMs.size()) {
            active_ = false;
            return std::nullopt;
        }
        const std::uint32_t delay = kStageDelaysMs[nextStageIndex_];
        ++nextStageIndex_;
        return delay;
    }

    void Cancel() noexcept {
        active_ = false;
        nextStageIndex_ = 0;
    }

    [[nodiscard]] bool IsActive() const noexcept { return active_; }
    [[nodiscard]] std::size_t CompletedSteps() const noexcept { return completedSteps_; }

private:
    bool active_ = false;
    std::size_t nextStageIndex_ = 0;
    std::size_t completedSteps_ = 0;
};

// Pure C++20 burst coalescer for display/device/setting topology notifications.
// Windows often emits 5-15 rapid notifications within 50-300 ms during hot-plug,
// Extend/Duplicate toggling, or primary monitor swap. Coalescing merges them into
// a single reconciliation pass while enforcing a bounded max wait so continuous
// bursts never starve execution.
class TopologyRefreshCoalescer {
public:
    static constexpr std::uint32_t kCoalesceWindowMs = 50u;
    static constexpr std::uint32_t kMaxCoalesceWaitMs = 150u;

    struct PendingBatch {
        bool verifyTapHealth = false;
        bool resetColorTopology = false;
        bool armSettleAfter = false;
        std::size_t eventCount = 0;
    };

    // Records an incoming topology notification at monotonic timestamp `nowMs` and
    // returns the delay (in ms) to arm/re-arm the one-shot coalescing timer.
    [[nodiscard]] std::uint32_t Enqueue(
        std::uint64_t nowMs,
        bool verifyTapHealth,
        bool resetColorTopology,
        bool armSettleAfter
    ) noexcept {
        if (!pending_) {
            pending_ = true;
            firstEnqueuedMs_ = nowMs;
            batch_ = PendingBatch{};
        }
        batch_.verifyTapHealth = batch_.verifyTapHealth || verifyTapHealth;
        batch_.resetColorTopology = batch_.resetColorTopology || resetColorTopology;
        batch_.armSettleAfter = batch_.armSettleAfter || armSettleAfter;
        ++batch_.eventCount;

        const std::uint64_t elapsedMs = (nowMs >= firstEnqueuedMs_) ? (nowMs - firstEnqueuedMs_) : 0u;
        if (elapsedMs >= kMaxCoalesceWaitMs) {
            return 1u;
        }
        const std::uint64_t remainingCapMs = kMaxCoalesceWaitMs - elapsedMs;
        return static_cast<std::uint32_t>(
            remainingCapMs < kCoalesceWindowMs ? remainingCapMs : kCoalesceWindowMs
        );
    }

    [[nodiscard]] std::optional<PendingBatch> TakePending() noexcept {
        if (!pending_) {
            return std::nullopt;
        }
        const PendingBatch out = batch_;
        pending_ = false;
        firstEnqueuedMs_ = 0;
        batch_ = PendingBatch{};
        return out;
    }

    void Cancel() noexcept {
        pending_ = false;
        firstEnqueuedMs_ = 0;
        batch_ = PendingBatch{};
    }

    [[nodiscard]] bool IsPending() const noexcept { return pending_; }
    [[nodiscard]] std::size_t PendingEventCount() const noexcept { return batch_.eventCount; }

private:
    bool pending_ = false;
    std::uint64_t firstEnqueuedMs_ = 0;
    PendingBatch batch_{};
};

// Bounded exponential backoff controller for GPU device-loss / surface recovery.
class RecoveryBackoff {
public:
    static constexpr std::array<std::uint32_t, 6> kBackoffDelaysMs = {
        250u, 500u, 1000u, 2000u, 4000u, 4000u
    };

    [[nodiscard]] std::optional<std::uint32_t> NextDelayMs() noexcept {
        if (attemptCount_ >= kBackoffDelaysMs.size()) {
            return std::nullopt;
        }
        const std::uint32_t delay = kBackoffDelaysMs[attemptCount_];
        ++attemptCount_;
        return delay;
    }

    void Reset() noexcept { attemptCount_ = 0; }

    [[nodiscard]] std::size_t AttemptCount() const noexcept { return attemptCount_; }
    [[nodiscard]] bool IsExhausted() const noexcept { return attemptCount_ >= kBackoffDelaysMs.size(); }

private:
    std::size_t attemptCount_ = 0;
};

} // namespace tintide
