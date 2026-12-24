#pragma once

#include "core/snapshot_channel.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>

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

[[nodiscard]] inline bool IsDeviceLostHResult(long hr) noexcept {
    const auto code = static_cast<std::uint32_t>(hr);
    return code == kDxgiErrorDeviceRemoved ||
           code == kDxgiErrorDeviceReset ||
           code == kDxgiErrorDriverInternal;
}

// One-shot multi-stage delayed geometry re-verification scheduler.
// Windows 11 XAML taskbar often settles 100-500 ms AFTER WM_DISPLAYCHANGE /
// WM_DPICHANGED / SPI_SETWORKAREA / resume events. This scheduler runs a short
// finite sequence of one-shot timers (+80ms -> +300ms -> +900ms) and disarms
// completely at rest (0 idle timers, 0 CPU).
class GeometrySettleScheduler {
public:
    static constexpr std::array<std::uint32_t, 3> kStageDelaysMs = {80u, 300u, 900u};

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
