#include "core/display_recovery.hpp"
#include "core/tap_contract.hpp"

#include <cstdint>
#include <iostream>
#include <string>

namespace {

int gFailures = 0;

void Expect(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

void TestSurfaceSpecChanged() {
    const tintide::SurfaceSpec base{1920, 60, 1536.0f, 48.0f};

    Expect(!tintide::SurfaceSpecChanged(base, base), "Identical SurfaceSpec should report unchanged");

    // Tiny float jitter under epsilon (0.25f) should be ignored.
    const tintide::SurfaceSpec tinyJitter{1920, 60, 1536.1f, 48.1f};
    Expect(!tintide::SurfaceSpecChanged(base, tinyJitter), "Sub-epsilon logical jitter should report unchanged");

    // Same physical pixels, different DPI scale (125% -> 150%): must be detected!
    const tintide::SurfaceSpec dpiOnly{1920, 60, 1280.0f, 40.0f};
    Expect(tintide::SurfaceSpecChanged(base, dpiOnly), "DPI-only logical dimension change must be detected");

    // Resolution change (physical pixels changed).
    const tintide::SurfaceSpec resChanged{2560, 60, 2048.0f, 48.0f};
    Expect(tintide::SurfaceSpecChanged(base, resChanged), "Physical width change must be detected");

    const tintide::SurfaceSpec heightChanged{1920, 72, 1536.0f, 48.0f};
    Expect(tintide::SurfaceSpecChanged(base, heightChanged), "Physical height change must be detected");
}

void TestGeometrySettleScheduler() {
    tintide::GeometrySettleScheduler sched;
    Expect(!sched.IsActive(), "Scheduler starts inactive");
    Expect(!sched.AdvanceOnTimer().has_value(), "Advancing inactive scheduler returns nullopt");

    const std::uint32_t d0 = sched.Trigger();
    Expect(d0 == 80u, "Stage 0 delay should be 80ms");
    Expect(sched.IsActive(), "Scheduler active after Trigger");

    const auto d1 = sched.AdvanceOnTimer();
    Expect(d1.has_value() && *d1 == 300u, "Stage 1 delay should be 300ms");
    Expect(sched.IsActive(), "Scheduler still active after stage 0");
    Expect(sched.CompletedSteps() == 1u, "Completed steps should be 1");

    const auto d2 = sched.AdvanceOnTimer();
    Expect(d2.has_value() && *d2 == 900u, "Stage 2 delay should be 900ms");
    Expect(sched.CompletedSteps() == 2u, "Completed steps should be 2");

    const auto d3 = sched.AdvanceOnTimer();
    Expect(!d3.has_value(), "Stage 3 should complete sequence and disarm");
    Expect(!sched.IsActive(), "Scheduler must be inactive at rest (0 idle timers)");
    Expect(sched.CompletedSteps() == 3u, "Completed steps should be 3");

    // Re-trigger mid-flight should cleanly reset back to stage 0.
    Expect(sched.Trigger() == 80u, "Re-trigger returns stage 0 delay");
    Expect(sched.AdvanceOnTimer().value_or(0u) == 300u, "Re-triggered stage 1 delay");
    Expect(sched.Trigger() == 80u, "Mid-flight re-trigger resets to 80ms");
    Expect(sched.CompletedSteps() == 0u, "Mid-flight re-trigger resets completed step count");

    sched.Cancel();
    Expect(!sched.IsActive(), "Cancel disarms scheduler");
    Expect(!sched.AdvanceOnTimer().has_value(), "Cancelled scheduler does not advance");
}

void TestRecoveryBackoff() {
    tintide::RecoveryBackoff backoff;
    Expect(!backoff.IsExhausted(), "Fresh backoff is not exhausted");
    Expect(backoff.AttemptCount() == 0u, "Fresh backoff attempt count is 0");

    const std::uint32_t expected[6] = {250u, 500u, 1000u, 2000u, 4000u, 4000u};
    for (std::size_t i = 0; i < 6; ++i) {
        const auto d = backoff.NextDelayMs();
        Expect(d.has_value() && *d == expected[i], "Backoff delay matches exponential schedule");
        Expect(backoff.AttemptCount() == i + 1, "Backoff attempt counter increments");
    }

    Expect(backoff.IsExhausted(), "Backoff should be exhausted after max attempts");
    Expect(!backoff.NextDelayMs().has_value(), "Exhausted backoff returns nullopt");

    backoff.Reset();
    Expect(!backoff.IsExhausted(), "Reset clears exhausted state");
    Expect(backoff.AttemptCount() == 0u, "Reset zeroes attempt count");
    Expect(backoff.NextDelayMs().value_or(0u) == 250u, "Reset restarts from 250ms");
}

void TestDeviceLostClassification() {
    Expect(
        tintide::IsDeviceLostHResult(static_cast<long>(0x887A0005u)),
        "DXGI_ERROR_DEVICE_REMOVED must classify as device lost"
    );
    Expect(
        tintide::IsDeviceLostHResult(static_cast<long>(0x887A0007u)),
        "DXGI_ERROR_DEVICE_RESET must classify as device lost"
    );
    Expect(
        tintide::IsDeviceLostHResult(static_cast<long>(0x887A0020u)),
        "DXGI_ERROR_DRIVER_INTERNAL_ERROR must classify as device lost"
    );
    Expect(!tintide::IsDeviceLostHResult(0L), "S_OK must not classify as device lost");
    Expect(
        !tintide::IsDeviceLostHResult(static_cast<long>(0x80070057u)),
        "E_INVALIDARG must not classify as device lost"
    );
}

void TestTapContractSyncSize() {
    static_assert(sizeof(tintide::tap::LegacyTapMessageV1) == 48, "LegacyTapMessageV1 size invariant");
    static_assert(sizeof(tintide::tap::TapMessage) == 56, "TapMessage V2 size invariant");
    static_assert(sizeof(tintide::tap::TapReply) == 16, "TapReply size invariant");
    Expect(
        static_cast<std::uint32_t>(tintide::tap::TapCommand::SyncSize) == 6u,
        "TapCommand::SyncSize must have stable wire value 6"
    );
    Expect(
        static_cast<std::uint32_t>(tintide::tap::TapCommand::UnmountSurface) == 8u,
        "TapCommand::UnmountSurface must have stable wire value 8"
    );
}

void TestSurfaceSpecListChanged() {
    const std::vector<tintide::TaskbarSurfaceSpec> dualA = {
        {0x2025Au, true, tintide::SurfaceSpec{1920u, 60u, 1536.0f, 48.0f}},
        {0xD0194u, false, tintide::SurfaceSpec{1920u, 48u, 1920.0f, 48.0f}}
    };
    const std::vector<tintide::TaskbarSurfaceSpec> dualSame = dualA;
    Expect(!tintide::SurfaceSpecListChanged(dualA, dualSame), "Identical multi-monitor spec list must not trigger change");

    auto secondaryDpiChanged = dualA;
    secondaryDpiChanged[1].spec.logicalWidth = 1536.0f;
    Expect(
        tintide::SurfaceSpecListChanged(dualA, secondaryDpiChanged),
        "Secondary monitor logical width/DPI change must trigger change"
    );

    auto secondaryKeyChanged = dualA;
    secondaryKeyChanged[1].taskbarKey = 0xE0200u;
    Expect(
        tintide::SurfaceSpecListChanged(dualA, secondaryKeyChanged),
        "Secondary taskbar HWND replacement must trigger change"
    );

    const std::vector<tintide::TaskbarSurfaceSpec> singleOnly = {dualA[0]};
    Expect(
        tintide::SurfaceSpecListChanged(dualA, singleOnly),
        "Monitor disconnect reducing list size must trigger change"
    );
}

} // namespace

int main() {
    TestSurfaceSpecChanged();
    TestSurfaceSpecListChanged();
    TestGeometrySettleScheduler();
    TestRecoveryBackoff();
    TestDeviceLostClassification();
    TestTapContractSyncSize();

    if (gFailures == 0) {
        std::cout << "[PASS] All recovery_tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] recovery_tests had " << gFailures << " failure(s).\n";
    return 1;
}
