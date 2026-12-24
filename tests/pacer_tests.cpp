#include "core/suppression.hpp"
#include "render/frame_pacer.hpp"

#include <atomic>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>

namespace {

int gFailures = 0;

void Expect(bool condition, const char* expr, int line) {
    if (!condition) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++gFailures;
    }
}

#define EXPECT_TRUE(expr) Expect(static_cast<bool>(expr), #expr, __LINE__)

void PreciseMockVBlank(std::chrono::microseconds duration) {
    const auto target = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < target) {
        std::this_thread::yield();
    }
}

void TestSleepBlocksAndWakesPromptly() {
    tintide::render::FramePacer pacer([]() -> HRESULT { return S_OK; });
    EXPECT_TRUE(pacer.Initialize());

    std::atomic<bool> stop{false};
    std::atomic<bool> entered{false};
    tintide::render::PaceResult result = tintide::render::PaceResult::NextFrame;
    std::chrono::milliseconds blockedMs{0};

    std::thread worker([&]() {
        entered.store(true, std::memory_order_release);
        const auto t0 = std::chrono::steady_clock::now();
        result = pacer.WaitForNextFrame(
            tintide::FrameRateTier::Sleep0Fps,
            t0,
            stop,
            "unit-test"
        );
        blockedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0
        );
    });

    while (!entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const auto wakeSent = std::chrono::steady_clock::now();
    pacer.Wake();
    worker.join();
    const auto wakeLatencyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - wakeSent
    );

    EXPECT_TRUE(result == tintide::render::PaceResult::WokenFromSleep);
    EXPECT_TRUE(pacer.SleepEntryCount() == 1u);
    EXPECT_TRUE(blockedMs.count() >= 40);
    EXPECT_TRUE(wakeLatencyMs.count() < 100);
}

void TestPreSignaledWakeDoesNotLoseSignal() {
    tintide::render::FramePacer pacer([]() -> HRESULT { return S_OK; });
    EXPECT_TRUE(pacer.Initialize());

    std::atomic<bool> stop{false};
    pacer.Wake();

    const auto t0 = std::chrono::steady_clock::now();
    const auto res = pacer.WaitForNextFrame(tintide::FrameRateTier::Sleep0Fps, t0, stop, "pre-wake");
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0
    );

    EXPECT_TRUE(res == tintide::render::PaceResult::WokenFromSleep);
    EXPECT_TRUE(elapsedMs.count() < 50);
}

void TestCalm30FpsPacesAcrossRefreshRatesAndInterrupts() {
    // 1) Simulated 60Hz VBlank (16.67ms): should take exactly 2 flushes (~33.3ms)
    int flushes60 = 0;
    tintide::render::FramePacer pacer60([&]() -> HRESULT {
        ++flushes60;
        PreciseMockVBlank(std::chrono::microseconds(16670));
        return S_OK;
    });
    EXPECT_TRUE(pacer60.Initialize());
    std::atomic<bool> stop{false};
    const auto res60 = pacer60.WaitForNextFrame(
        tintide::FrameRateTier::Calm30Fps,
        std::chrono::steady_clock::now(),
        stop
    );
    EXPECT_TRUE(res60 == tintide::render::PaceResult::NextFrame);
    EXPECT_TRUE(flushes60 == 2);

    // 2) Simulated 120Hz VBlank (8.33ms): should take exactly 4 flushes (~33.3ms)
    int flushes120 = 0;
    tintide::render::FramePacer pacer120([&]() -> HRESULT {
        ++flushes120;
        PreciseMockVBlank(std::chrono::microseconds(8330));
        return S_OK;
    });
    EXPECT_TRUE(pacer120.Initialize());
    const auto res120 = pacer120.WaitForNextFrame(
        tintide::FrameRateTier::Calm30Fps,
        std::chrono::steady_clock::now(),
        stop
    );
    EXPECT_TRUE(res120 == tintide::render::PaceResult::NextFrame);
    EXPECT_TRUE(flushes120 == 4);

    // 3) Wake during first Calm30Fps VBlank must interrupt immediately without waiting for extra VBlanks
    int flushesInterrupt = 0;
    tintide::render::FramePacer* pacerPtr = nullptr;
    tintide::render::FramePacer pacerInt([&]() -> HRESULT {
        ++flushesInterrupt;
        PreciseMockVBlank(std::chrono::microseconds(8330));
        if (flushesInterrupt == 1 && pacerPtr != nullptr) {
            pacerPtr->Wake();
        }
        return S_OK;
    });
    pacerPtr = &pacerInt;
    EXPECT_TRUE(pacerInt.Initialize());
    const auto resInt = pacerInt.WaitForNextFrame(
        tintide::FrameRateTier::Calm30Fps,
        std::chrono::steady_clock::now(),
        stop
    );
    EXPECT_TRUE(resInt == tintide::render::PaceResult::Interrupted);
    EXPECT_TRUE(flushesInterrupt == 1);
}

void TestDwmFailureAndSpinGuard() {
    std::atomic<bool> stop{false};

    // Failing DwmFlush in Active60Fps must wait ~16ms rather than spinning
    tintide::render::FramePacer failPacer([]() -> HRESULT { return E_FAIL; });
    EXPECT_TRUE(failPacer.Initialize());
    const auto t0 = std::chrono::steady_clock::now();
    const auto resActive = failPacer.WaitForNextFrame(
        tintide::FrameRateTier::Active60Fps,
        t0,
        stop
    );
    const auto activeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0
    );
    EXPECT_TRUE(resActive == tintide::render::PaceResult::NextFrame);
    EXPECT_TRUE(activeMs.count() >= 10);

    // Instant 0ms S_OK spin in Calm30Fps must engage fallback wait (~33ms)
    int instantFlushes = 0;
    tintide::render::FramePacer spinPacer([&]() -> HRESULT {
        ++instantFlushes;
        return S_OK;
    });
    EXPECT_TRUE(spinPacer.Initialize());
    const auto t1 = std::chrono::steady_clock::now();
    const auto resCalm = spinPacer.WaitForNextFrame(
        tintide::FrameRateTier::Calm30Fps,
        t1,
        stop
    );
    const auto calmMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t1
    );
    EXPECT_TRUE(resCalm == tintide::render::PaceResult::NextFrame);
    EXPECT_TRUE(instantFlushes == 1);
    EXPECT_TRUE(calmMs.count() >= 20);
}

void TestSuppressionFlagsAggregation() {
    tintide::SuppressionFlags flags{};
    EXPECT_TRUE(!flags.Any());
    EXPECT_TRUE(!flags.IsDisplayFrozen());
    EXPECT_TRUE(!flags.IsUserPaused());
    EXPECT_TRUE(!flags.NeedsQunsRecheck());
    EXPECT_TRUE(flags.DescribeReasons() == "none");
    EXPECT_TRUE(flags.DescribeFrozenReasons() == "none");

    flags.fullscreenOrQuns = true;
    EXPECT_TRUE(flags.Any());
    EXPECT_TRUE(flags.IsDisplayFrozen());
    EXPECT_TRUE(!flags.IsUserPaused());
    EXPECT_TRUE(flags.NeedsQunsRecheck());
    EXPECT_TRUE(flags.DescribeReasons() == "fullscreenOrQuns");
    EXPECT_TRUE(flags.DescribeFrozenReasons() == "fullscreenOrQuns");

    flags.userPaused = true;
    EXPECT_TRUE(flags.Any());
    EXPECT_TRUE(flags.IsDisplayFrozen());
    EXPECT_TRUE(flags.IsUserPaused());
    EXPECT_TRUE(!flags.NeedsQunsRecheck());
    EXPECT_TRUE(flags.DescribeReasons().find("userPaused") != std::string::npos);
    EXPECT_TRUE(flags.DescribeReasons().find("fullscreenOrQuns") != std::string::npos);
    EXPECT_TRUE(flags.DescribeFrozenReasons() == "fullscreenOrQuns");

    // Pure user pause must NOT trigger passive display-freeze (it drains smoothly to transparent instead)
    flags.fullscreenOrQuns = false;
    EXPECT_TRUE(flags.Any());
    EXPECT_TRUE(!flags.IsDisplayFrozen());
    EXPECT_TRUE(flags.IsUserPaused());
    EXPECT_TRUE(!flags.NeedsQunsRecheck());
    EXPECT_TRUE(flags.DescribeReasons() == "userPaused");
    EXPECT_TRUE(flags.DescribeFrozenReasons() == "none");

    flags.userPaused = false;
    flags.sessionLocked = true;
    flags.displayOff = true;
    EXPECT_TRUE(flags.Any());
    EXPECT_TRUE(flags.IsDisplayFrozen());
    EXPECT_TRUE(!flags.IsUserPaused());
    EXPECT_TRUE(!flags.NeedsQunsRecheck());
    EXPECT_TRUE(flags.DescribeReasons() == "sessionLocked, displayOff");
    EXPECT_TRUE(flags.DescribeFrozenReasons() == "sessionLocked, displayOff");

    flags.sessionLocked = false;
    flags.displayOff = false;
    flags.systemSuspended = true;
    EXPECT_TRUE(flags.Any());
    EXPECT_TRUE(flags.IsDisplayFrozen());
    EXPECT_TRUE(flags.DescribeReasons() == "systemSuspended");
    EXPECT_TRUE(flags.DescribeFrozenReasons() == "systemSuspended");

    // Permanent renderingDisabled behaves like user-pause (smooth drain + 0 fps transparent sleep)
    flags.systemSuspended = false;
    flags.renderingDisabled = true;
    EXPECT_TRUE(flags.Any());
    EXPECT_TRUE(!flags.IsDisplayFrozen());
    EXPECT_TRUE(flags.IsUserPaused());
    EXPECT_TRUE(!flags.NeedsQunsRecheck());
    EXPECT_TRUE(flags.DescribeReasons() == "renderingDisabled");
}

void TestPerformanceModesMultiVBlankPacing() {
    auto countFlushesAt60Hz = [](tintide::FrameRateTier tier, std::string_view perfMode) {
        int flushes = 0;
        tintide::render::FramePacer pacer([&]() -> HRESULT {
            ++flushes;
            PreciseMockVBlank(std::chrono::microseconds(16670));
            return S_OK;
        });
        EXPECT_TRUE(pacer.Initialize());
        std::atomic<bool> stop{false};
        const auto res = pacer.WaitForNextFrame(
            tier,
            std::chrono::steady_clock::now(),
            stop,
            {},
            perfMode
        );
        EXPECT_TRUE(res == tintide::render::PaceResult::NextFrame);
        return flushes;
    };

    // smooth: Active=60fps (1 VBlank), Calm=30fps (2 VBlanks)
    EXPECT_TRUE(countFlushesAt60Hz(tintide::FrameRateTier::Active60Fps, "smooth") == 1);
    EXPECT_TRUE(countFlushesAt60Hz(tintide::FrameRateTier::Calm30Fps, "smooth") == 2);

    // eco: Active=30fps (2 VBlanks), Calm=20fps (3 VBlanks)
    EXPECT_TRUE(countFlushesAt60Hz(tintide::FrameRateTier::Active60Fps, "eco") == 2);
    EXPECT_TRUE(countFlushesAt60Hz(tintide::FrameRateTier::Calm30Fps, "eco") == 3);

    // ultra_eco: Active=15fps (4 VBlanks), Calm=15fps (4 VBlanks)
    EXPECT_TRUE(countFlushesAt60Hz(tintide::FrameRateTier::Active60Fps, "ultra_eco") == 4);
    EXPECT_TRUE(countFlushesAt60Hz(tintide::FrameRateTier::Calm30Fps, "ultra_eco") == 4);
}

void TestMultiScreenTierAndSuppressionAggregation() {
    using tintide::FrameRateTier;

    // Empty or all Sleep0Fps -> Sleep0Fps (zero spin)
    EXPECT_TRUE(tintide::AggregateFrameRateTiers({}) == FrameRateTier::Sleep0Fps);
    EXPECT_TRUE(
        tintide::AggregateFrameRateTiers({FrameRateTier::Sleep0Fps, FrameRateTier::Sleep0Fps}) ==
        FrameRateTier::Sleep0Fps
    );

    // One screen frozen/asleep while another is calm -> Calm30Fps
    EXPECT_TRUE(
        tintide::AggregateFrameRateTiers({FrameRateTier::Sleep0Fps, FrameRateTier::Calm30Fps}) ==
        FrameRateTier::Calm30Fps
    );

    // One screen active while another is frozen or calm -> Active60Fps
    EXPECT_TRUE(
        tintide::AggregateFrameRateTiers({FrameRateTier::Sleep0Fps, FrameRateTier::Active60Fps}) ==
        FrameRateTier::Active60Fps
    );
    EXPECT_TRUE(
        tintide::AggregateFrameRateTiers({FrameRateTier::Calm30Fps, FrameRateTier::Active60Fps}) ==
        FrameRateTier::Active60Fps
    );

    // Multi-screen suppression summary: partial fullscreen vs all-screen fullscreen vs global lock
    tintide::SuppressionFlags globalFlags{};
    const auto noneSupp = tintide::ComputeMultiScreenSuppression(globalFlags, 2, 0);
    EXPECT_TRUE(!noneSupp.allFrozen && !noneSupp.anyFullscreenOrQuns);

    const auto partialSupp = tintide::ComputeMultiScreenSuppression(globalFlags, 2, 1);
    EXPECT_TRUE(!partialSupp.allFrozen && partialSupp.anyFullscreenOrQuns);

    const auto allFullscreen = tintide::ComputeMultiScreenSuppression(globalFlags, 2, 2);
    EXPECT_TRUE(allFullscreen.allFrozen && allFullscreen.anyFullscreenOrQuns);

    globalFlags.sessionLocked = true;
    const auto locked = tintide::ComputeMultiScreenSuppression(globalFlags, 2, 0);
    EXPECT_TRUE(locked.allFrozen && !locked.anyFullscreenOrQuns);
}

} // namespace

int main() {
    TestSleepBlocksAndWakesPromptly();
    TestPreSignaledWakeDoesNotLoseSignal();
    TestCalm30FpsPacesAcrossRefreshRatesAndInterrupts();
    TestDwmFailureAndSpinGuard();
    TestSuppressionFlagsAggregation();
    TestPerformanceModesMultiVBlankPacing();
    TestMultiScreenTierAndSuppressionAggregation();

    if (gFailures == 0) {
        std::cout << "[PASS] pacer_tests (7/7 groups passed)\n";
        return 0;
    }
    std::cerr << "[FAIL] pacer_tests had " << gFailures << " failure(s)\n";
    return 1;
}
