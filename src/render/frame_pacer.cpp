#include "render/frame_pacer.hpp"

#include "core/logger.hpp"

#include <dwmapi.h>

#include <algorithm>
#include <string>

namespace tintide::render {

namespace {

// 30.0 ms threshold locks to 2 VBlanks (~33.3 ms) at 60 Hz and 4 VBlanks (~33.3 ms) at 120 Hz.
constexpr auto kCalmMinFrameInterval = std::chrono::microseconds(30000);
constexpr auto kCalmFallbackTargetMs = std::chrono::milliseconds(33);
constexpr auto kSpinGuardMinFlush = std::chrono::microseconds(500);
constexpr int kMaxCalmFlushIterations = 12;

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
    std::string_view sleepReason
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

    if (tier == FrameRateTier::Active60Fps) {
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

    // FrameRateTier::Calm30Fps
    if (::WaitForSingleObject(wakeEvent_.Get(), 0u) == WAIT_OBJECT_0) {
        return PaceResult::Interrupted;
    }

    for (int iter = 0; iter < kMaxCalmFlushIterations; ++iter) {
        const auto flushStart = std::chrono::steady_clock::now();
        const HRESULT hr = InvokeFlush();
        const auto now = std::chrono::steady_clock::now();
        const auto flushElapsed = now - flushStart;

        if (stopRequested.load(std::memory_order_acquire)) {
            return PaceResult::Interrupted;
        }

        if (FAILED(hr) || flushElapsed < kSpinGuardMinFlush) {
            const auto totalElapsed = now - frameStart;
            const auto remaining = kCalmFallbackTargetMs -
                std::chrono::duration_cast<std::chrono::milliseconds>(totalElapsed);
            const DWORD waitMs = static_cast<DWORD>(std::clamp<std::int64_t>(remaining.count(), 1, 33));
            const DWORD w = ::WaitForSingleObject(wakeEvent_.Get(), waitMs);
            if (stopRequested.load(std::memory_order_acquire) || w == WAIT_OBJECT_0) {
                return PaceResult::Interrupted;
            }
            return PaceResult::NextFrame;
        }

        if (::WaitForSingleObject(wakeEvent_.Get(), 0u) == WAIT_OBJECT_0) {
            return PaceResult::Interrupted;
        }

        if ((now - frameStart) >= kCalmMinFrameInterval) {
            return PaceResult::NextFrame;
        }
    }

    return stopRequested.load(std::memory_order_acquire)
        ? PaceResult::Interrupted
        : PaceResult::NextFrame;
}

} // namespace tintide::render
