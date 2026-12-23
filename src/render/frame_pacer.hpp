#pragma once

#include "core/raii.hpp"
#include "core/types.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

namespace tintide::render {

enum class PaceResult : std::uint8_t {
    NextFrame = 0,
    WokenFromSleep = 1,
    Interrupted = 2
};

// 3-tier adaptive frame pacer for the dedicated render thread:
// - Active60Fps : single DwmFlush() per frame (matches monitor VSync)
// - Calm30Fps   : multi-VBlank pacing to ~30 fps, immediately interruptible via Wake()
// - Sleep0Fps   : blocks on WaitForSingleObject(INFINITE) for 0% CPU/GPU until Wake()
class FramePacer {
public:
    using FlushCallback = std::function<HRESULT()>;

    FramePacer() = default;
    explicit FramePacer(FlushCallback flushFn);
    ~FramePacer() = default;

    FramePacer(const FramePacer&) = delete;
    FramePacer& operator=(const FramePacer&) = delete;

    bool Initialize();
    void Wake() noexcept;

    PaceResult WaitForNextFrame(
        FrameRateTier tier,
        std::chrono::steady_clock::time_point frameStart,
        const std::atomic<bool>& stopRequested,
        std::string_view sleepReason = {},
        std::string_view performanceMode = "smooth"
    );

    [[nodiscard]] bool IsInitialized() const noexcept { return static_cast<bool>(wakeEvent_); }
    [[nodiscard]] std::optional<FrameRateTier> CurrentTier() const noexcept { return lastTier_; }
    [[nodiscard]] std::uint64_t SleepEntryCount() const noexcept {
        return sleepEntryCount_.load(std::memory_order_acquire);
    }

    static const char* TierName(FrameRateTier tier) noexcept;

private:
    void LogTierTransitionIfNeeded(FrameRateTier tier, std::string_view sleepReason);
    HRESULT InvokeFlush();

    UniqueHandle wakeEvent_;
    FlushCallback flushFn_;
    std::optional<FrameRateTier> lastTier_;
    std::atomic<std::uint64_t> sleepEntryCount_{0};
};

} // namespace tintide::render
