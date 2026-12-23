#include "render/frame_pacer.hpp"

#include "core/logger.hpp"

#include <dwmapi.h>

#include <algorithm>
#include <string>

namespace tintide::render {

namespace {

// Multi-VBlank pacing thresholds (lock cleanly to integer VBlanks at 60/120/144/240 Hz):
// - 30 fps: 30.0 ms -> 2 VBlanks @ 60 Hz (~33.3 ms), 4 VBlanks @ 120 Hz (~33.3 ms)
// - 20 fps: 46.0 ms -> 3 VBlanks @ 60 Hz (~50.0 ms), 6 VBlanks @ 120 Hz (~50.0 ms)
// - 15 fps: 62.0 ms -> 4 VBlanks @ 60 Hz (~66.7 ms), 8 VBlanks @ 120 Hz (~66.7 ms)
constexpr auto kFps30MinInterval = std::chrono::microseconds(30000);
constexpr auto kFps30FallbackMs = std::chrono::milliseconds(33);
constexpr auto kFps20MinInterval = std::chrono::microseconds(46000);
constexpr auto kFps20FallbackMs = std::chrono::milliseconds(50);
constexpr auto kFps15MinInterval = std::chrono::microseconds(62000);
constexpr auto kFps15FallbackMs = std::chrono::milliseconds(67);
constexpr auto kSpinGuardMinFlush = std::chrono::microseconds(500);
constexpr int kMaxMultiVBlankFlushIterations = 32;

} // namespace

FramePacer::FramePacer(FlushCallback flushFn)
    : flushFn_(std::move(flushFn)) {}

const char* FramePacer::TierName(FrameRateTier tier) noexcept {
    switch (tier) {
        case FrameRateTier::Sleep0Fps:
            return "Sleep0Fps";
        case FrameRateTier::Calm30Fps:
            return "Calm30Fps";
        case FrameRateTier::Active60Fps:
            return "Active60Fps";
        default:
            return "Unknown";
    }
}

bool FramePacer::Initialize() {
    if (wakeEvent_) {
        return true;
    }

    // Auto-reset event ensures Wake() issued right before WaitForSingleObject() is never lost.
    HANDLE rawEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (rawEvent == nullptr) {
        LogError("FramePacer", "CreateEventW(wakeEvent) failed: " + Logger::FormatWin32Error(::GetLastError()));
        return false;
    }

    wakeEvent_.Reset(rawEvent);
    return true;
}

void FramePacer::Wake() noexcept {
    if (wakeEvent_) {
        ::SetEvent(wakeEvent_.Get());
    }
}

HRESULT FramePacer::InvokeFlush() {
    if (flushFn_) {
        return flushFn_();
    }
    return ::DwmFlush();
}

void FramePacer::LogTierTransitionIfNeeded(FrameRateTier tier, std::string_view sleepReason) {
    if (lastTier_.has_value() && *lastTier_ == tier) {
        return;
    }

    std::string msg = "Tier: ";
    msg += lastTier_.has_value() ? TierName(*lastTier_) : "Init";
    msg += " -> ";
    msg += TierName(tier);
    if (tier == FrameRateTier::Sleep0Fps && !sleepReason.empty()) {
        msg += " (";
        msg.append(sleepReason.data(), sleepReason.size());
        msg += ")";
    }
    LogDebug("FramePacer", msg);
    lastTier_ = tier;
}

PaceResult FramePacer::WaitForNextFrame(
    FrameRateTier tier,
    std::chrono::steady_clock::time_point frameStart,
    const std::atomic<bool>& stopRequested,
    std::string_view sleepReason,
    std::string_view performanceMode
) {
    LogTierTransitionIfNeeded(tier, sleepReason);

    if (stopRequested.load(std::memory_order_acquire)) {
        return PaceResult::Interrupted;
    }

    if (!wakeEvent_) {
        if (!Initialize()) {
            ::Sleep(16);
            return stopRequested.load(std::memory_order_acquire)
                ? PaceResult::Interrupted
                : PaceResult::NextFrame;
        }
    }

    if (tier == FrameRateTier::Sleep0Fps) {
        sleepEntryCount_.fetch_add(1, std::memory_order_release);
        const DWORD waitRes = ::WaitForSingleObject(wakeEvent_.Get(), INFINITE);
        if (waitRes == WAIT_FAILED) {
            LogError(
                "FramePacer",
                "WaitForSingleObject(Sleep0Fps) failed: " + Logger::FormatWin32Error(::GetLastError())
            );
            ::Sleep(50);
        }
        return stopRequested.load(std::memory_order_acquire)
            ? PaceResult::Interrupted
            : PaceResult::WokenFromSleep;
    }

    // Resolve target multi-VBlank pacing interval according to performanceMode:
    // - "smooth"    : Active=60fps (1 VBlank), Calm=30fps
    // - "eco"       : Active=30fps,            Calm=20fps
    // - "ultra_eco" : Active=15fps,            Calm=15fps
    const bool useSingleVBlank = (tier == FrameRateTier::Active60Fps) &&
                                 (performanceMode != "eco" && performanceMode != "ultra_eco");
    if (useSingleVBlank) {
        const auto flushStart = std::chrono::steady_clock::now();
        const HRESULT hr = InvokeFlush();
        const auto flushElapsed = std::chrono::steady_clock::now() - flushStart;

        if (FAILED(hr) || flushElapsed < kSpinGuardMinFlush) {
            const DWORD w = ::WaitForSingleObject(wakeEvent_.Get(), 16u);
            if (stopRequested.load(std::memory_order_acquire) || w == WAIT_OBJECT_0) {
                return PaceResult::Interrupted;
            }
        }

        return stopRequested.load(std::memory_order_acquire)
            ? PaceResult::Interrupted
            : PaceResult::NextFrame;
    }

    auto minInterval = kFps30MinInterval;
    auto fallbackTargetMs = kFps30FallbackMs;
    if (performanceMode == "ultra_eco") {
        minInterval = kFps15MinInterval;
        fallbackTargetMs = kFps15FallbackMs;
    } else if (performanceMode == "eco" && tier == FrameRateTier::Calm30Fps) {
        minInterval = kFps20MinInterval;
        fallbackTargetMs = kFps20FallbackMs;
    }

    // Multi-VBlank pacing (30 / 20 / 15 fps), immediately interruptible via Wake()
    if (::WaitForSingleObject(wakeEvent_.Get(), 0u) == WAIT_OBJECT_0) {
        return PaceResult::Interrupted;
    }

    for (int iter = 0; iter < kMaxMultiVBlankFlushIterations; ++iter) {
        const auto flushStart = std::chrono::steady_clock::now();
        const HRESULT hr = InvokeFlush();
        const auto now = std::chrono::steady_clock::now();
        const auto flushElapsed = now - flushStart;

        if (stopRequested.load(std::memory_order_acquire)) {
            return PaceResult::Interrupted;
        }

        if (FAILED(hr) || flushElapsed < kSpinGuardMinFlush) {
            const auto totalElapsed = now - frameStart;
            const auto remaining = fallbackTargetMs -
                std::chrono::duration_cast<std::chrono::milliseconds>(totalElapsed);
            const DWORD waitMs = static_cast<DWORD>(std::clamp<std::int64_t>(
                remaining.count(),
                1,
                fallbackTargetMs.count()
            ));
            const DWORD w = ::WaitForSingleObject(wakeEvent_.Get(), waitMs);
            if (stopRequested.load(std::memory_order_acquire) || w == WAIT_OBJECT_0) {
                return PaceResult::Interrupted;
            }
            return PaceResult::NextFrame;
        }

        if (::WaitForSingleObject(wakeEvent_.Get(), 0u) == WAIT_OBJECT_0) {
            return PaceResult::Interrupted;
        }

        if ((now - frameStart) >= minInterval) {
            return PaceResult::NextFrame;
        }
    }

    return stopRequested.load(std::memory_order_acquire)
        ? PaceResult::Interrupted
        : PaceResult::NextFrame;
}

} // namespace tintide::render
