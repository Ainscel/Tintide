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
    Expect(d3.has_value() && *d3 == 1800u, "Stage 3 delay should be 1800ms");
    Expect(sched.IsActive(), "Scheduler still active after stage 2");
    Expect(sched.CompletedSteps() == 3u, "Completed steps should be 3");

    const auto d4 = sched.AdvanceOnTimer();
    Expect(!d4.has_value(), "Stage 4 should complete sequence and disarm");
    Expect(!sched.IsActive(), "Scheduler must be inactive at rest (0 idle timers)");
    Expect(sched.CompletedSteps() == 4u, "Completed steps should be 4");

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
    Expect(
        static_cast<std::uint32_t>(tintide::tap::TapCommand::RescanSlots) == 9u,
        "TapCommand::RescanSlots must have stable wire value 9"
    );
}

void TestComputeTopologyDiff() {
    const tintide::TaskbarSurfaceSpec primary125{0x2025Au, true, tintide::SurfaceSpec{1920u, 60u, 1536.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec primary150{0x2025Au, true, tintide::SurfaceSpec{1920u, 72u, 1280.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec secondary100{0xD0194u, false, tintide::SurfaceSpec{2480u, 48u, 2480.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec secondary125{0xD0194u, false, tintide::SurfaceSpec{2480u, 60u, 1984.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec secondaryNew{0xE0200u, false, tintide::SurfaceSpec{1920u, 48u, 1920.0f, 48.0f}};

    // 1. Identical topology -> no change
    {
        const auto diff = tintide::ComputeTopologyDiff({primary125, secondary100}, {primary125, secondary100});
        Expect(!diff.HasAnyChange(), "Identical topology should report no change");
        Expect(diff.unchangedKeys.size() == 2u, "Both screens should be unchanged");
    }

    // 2. Single -> Dual hot-plug: secondary added, primary untouched
    {
        const auto diff = tintide::ComputeTopologyDiff({primary125}, {primary125, secondary100});
        Expect(diff.HasAnyChange(), "Hot-plug must report topology change");
        Expect(!diff.primaryKeyChanged, "Primary key should remain unchanged");
        Expect(diff.addedKeys.size() == 1u && diff.addedKeys[0] == 0xD0194u, "Added key should match secondary HWND");
        Expect(diff.removedKeys.empty(), "No keys should be removed on hot-plug");
        Expect(diff.resizedOrDpiChangedKeys.empty(), "Primary should not be marked resized on hot-plug");
        Expect(diff.unchangedKeys.size() == 1u && diff.unchangedKeys[0] == 0x2025Au, "Primary must remain untouched");
    }

    // 3. Dual -> Single disconnect: secondary removed, primary untouched
    {
        const auto diff = tintide::ComputeTopologyDiff({primary125, secondary100}, {primary125});
        Expect(diff.HasAnyChange(), "Monitor disconnect must report topology change");
        Expect(!diff.primaryKeyChanged, "Primary key should remain unchanged on secondary disconnect");
        Expect(diff.addedKeys.empty(), "No keys should be added on disconnect");
        Expect(diff.removedKeys.size() == 1u && diff.removedKeys[0] == 0xD0194u, "Removed key should match disconnected secondary");
        Expect(diff.unchangedKeys.size() == 1u && diff.unchangedKeys[0] == 0x2025Au, "Primary must remain untouched on disconnect");
    }

    // 4. Secondary DPI/resolution change only: primary remains untouched
    {
        const auto diff = tintide::ComputeTopologyDiff({primary125, secondary100}, {primary125, secondary125});
        Expect(diff.HasAnyChange(), "Secondary DPI change must be detected");
        Expect(diff.addedKeys.empty() && diff.removedKeys.empty(), "DPI change must not add or remove slots");
        Expect(
            diff.resizedOrDpiChangedKeys.size() == 1u && diff.resizedOrDpiChangedKeys[0] == 0xD0194u,
            "Only secondary should be in resizedOrDpiChangedKeys"
        );
        Expect(
            diff.unchangedKeys.size() == 1u && diff.unchangedKeys[0] == 0x2025Au,
            "Primary must stay in unchangedKeys when only secondary DPI changes"
        );
    }

    // 5. Compound change: primary DPI changes + old secondary replaced by new secondary
    {
        const auto diff = tintide::ComputeTopologyDiff({primary125, secondary100}, {primary150, secondaryNew});
        Expect(diff.HasAnyChange(), "Compound change must be detected");
        Expect(diff.removedKeys.size() == 1u && diff.removedKeys[0] == 0xD0194u, "Old secondary must be removed");
        Expect(diff.addedKeys.size() == 1u && diff.addedKeys[0] == 0xE0200u, "New secondary must be added");
        Expect(
            diff.resizedOrDpiChangedKeys.size() == 1u && diff.resizedOrDpiChangedKeys[0] == 0x2025Au,
            "Primary DPI change must be tracked independently"
        );
        Expect(diff.unchangedKeys.empty(), "No screens unchanged in compound change");
    }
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

void TestTopologyRefreshCoalescer() {
    tintide::TopologyRefreshCoalescer coalescer;
    Expect(!coalescer.IsPending(), "Fresh coalescer must start idle");
    Expect(!coalescer.TakePending().has_value(), "Idle coalescer TakePending returns nullopt");

    // 1. Burst within 50ms merges flags via OR and tracks count
    const std::uint32_t d0 = coalescer.Enqueue(1000u, false, false, false);
    Expect(d0 == 50u, "First enqueue returns 50ms coalesce window");
    Expect(coalescer.IsPending() && coalescer.PendingEventCount() == 1u, "Pending count is 1");

    const std::uint32_t d1 = coalescer.Enqueue(1020u, true, false, true);
    Expect(d1 == 50u, "Second enqueue at +20ms still within 150ms cap returns 50ms");
    Expect(coalescer.PendingEventCount() == 2u, "Pending count is 2");

    // 2. Approaching 150ms max-wait cap truncates delay to remaining cap
    const std::uint32_t d2 = coalescer.Enqueue(1120u, false, true, false);
    Expect(d2 == 30u, "Enqueue at +120ms must clamp delay to remaining 30ms of 150ms cap");

    // 3. Past 150ms cap forces immediate 1ms flush so bursts never starve execution
    const std::uint32_t d3 = coalescer.Enqueue(1160u, false, false, false);
    Expect(d3 == 1u, "Enqueue past 150ms cap must return 1ms immediate flush");

    const auto batch = coalescer.TakePending();
    Expect(batch.has_value(), "TakePending returns merged batch");
    if (batch.has_value()) {
        Expect(batch->verifyTapHealth, "Merged batch preserves verifyTapHealth=true");
        Expect(batch->resetColorTopology, "Merged batch preserves resetColorTopology=true");
        Expect(batch->armSettleAfter, "Merged batch preserves armSettleAfter=true");
        Expect(batch->eventCount == 4u, "Merged batch records all 4 coalesced events");
    }
    Expect(!coalescer.IsPending(), "TakePending resets coalescer to idle");
    Expect(!coalescer.TakePending().has_value(), "Second TakePending returns nullopt");

    // 4. Cancel clears pending state cleanly
    (void)coalescer.Enqueue(2000u, true, true, true);
    Expect(coalescer.IsPending(), "Coalescer pending after re-enqueue");
    coalescer.Cancel();
    Expect(!coalescer.IsPending(), "Cancel disarms coalescer");
    Expect(coalescer.PendingEventCount() == 0u, "Cancel zeroes event count");
    Expect(!coalescer.TakePending().has_value(), "Cancelled coalescer yields nullopt");
}

void TestTopologyDiffEdgeCases() {
    const tintide::TaskbarSurfaceSpec monA_primary{0x2025Au, true, tintide::SurfaceSpec{1920u, 60u, 1536.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec monB_secondary{0xD0194u, false, tintide::SurfaceSpec{1920u, 60u, 1536.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec monA_secondary{0x2025Au, false, tintide::SurfaceSpec{1920u, 60u, 1536.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec monB_primary{0xD0194u, true, tintide::SurfaceSpec{1920u, 60u, 1536.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec monB_recreated{0xF0900u, false, tintide::SurfaceSpec{1920u, 60u, 1536.0f, 48.0f}};
    const tintide::TaskbarSurfaceSpec monC_secondary{0xE0300u, false, tintide::SurfaceSpec{2560u, 48u, 2560.0f, 48.0f}};

    // 1. Primary role swap with identical resolution & DPI must still report change
    {
        const auto diff = tintide::ComputeTopologyDiff(
            {monA_primary, monB_secondary},
            {monB_primary, monA_secondary}
        );
        Expect(diff.primaryKeyChanged, "Primary role swap must set primaryKeyChanged");
        Expect(diff.HasAnyChange(), "Primary role swap must report HasAnyChange()");
        Expect(diff.addedKeys.empty() && diff.removedKeys.empty(), "Role swap without HWND destruction adds/removes no keys");
    }

    // 2. Secondary taskbar destroy-and-recreate race (same geometry, new HWND)
    {
        const auto diff = tintide::ComputeTopologyDiff(
            {monA_primary, monB_secondary},
            {monA_primary, monB_recreated}
        );
        Expect(diff.removedKeys.size() == 1u && diff.removedKeys[0] == 0xD0194u, "Destroyed secondary HWND must be removed");
        Expect(diff.addedKeys.size() == 1u && diff.addedKeys[0] == 0xF0900u, "Recreated secondary HWND must be added");
        Expect(diff.unchangedKeys.size() == 1u && diff.unchangedKeys[0] == 0x2025Au, "Primary must stay untouched during secondary recreate");
    }

    // 3. Multi-screen -> Single-screen degradation cleans up all secondary keys
    {
        const auto diff = tintide::ComputeTopologyDiff(
            {monA_primary, monB_secondary, monC_secondary},
            {monA_primary}
        );
        Expect(diff.removedKeys.size() == 2u, "Returning from 3 monitors to 1 must remove both secondaries");
        Expect(diff.addedKeys.empty(), "Returning to single monitor adds no keys");
        Expect(diff.unchangedKeys.size() == 1u && diff.unchangedKeys[0] == 0x2025Au, "Primary stays untouched on single-monitor degradation");
    }
}

} // namespace

int main() {
    TestSurfaceSpecChanged();
    TestSurfaceSpecListChanged();
    TestGeometrySettleScheduler();
    TestRecoveryBackoff();
    TestDeviceLostClassification();
    TestTapContractSyncSize();
    TestComputeTopologyDiff();
    TestTopologyRefreshCoalescer();
    TestTopologyDiffEdgeCases();

    if (gFailures == 0) {
        std::cout << "[PASS] All recovery_tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] recovery_tests had " << gFailures << " failure(s).\n";
    return 1;
}
