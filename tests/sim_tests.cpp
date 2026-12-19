#include "sim/pigment_sim.hpp"
#include "sim/tide_sim.hpp"

#include <cmath>
#include <iostream>
#include <string>

namespace {

int gFailures = 0;

void Expect(bool condition, const char* expr, int line) {
    if (!condition) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++gFailures;
    }
}

#define TINTIDE_EXPECT(cond) Expect((cond), #cond, __LINE__)

void TestTideRiseAndFallScaffold() {
    tintide::sim::TideSim sim(42u);
    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    tintide::RenderFrame frame{};

    // Rise toward fullscreen
    snap.hasMaximizedWindow = true;
    for (int i = 0; i < 180; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    TINTIDE_EXPECT(frame.maxTide > 0.90f);
    TINTIDE_EXPECT(frame.attached > 0.95f);

    // Direction shift must update drain center cleanly (non-rewinding scaffold)
    const float prevDrain = sim.DrainCenter();
    snap.hasMaximizedWindow = false;
    sim.Step(1.0f / 60.0f, snap, cfg, frame);
    TINTIDE_EXPECT(std::abs(sim.DrainCenter() - prevDrain) > 0.001f);

    for (int i = 0; i < 300; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    TINTIDE_EXPECT(frame.maxTide < 0.05f);
    TINTIDE_EXPECT(frame.mouseEnergy == 0.0f);
}

void TestSleepTierWhenShorelineDisabled() {
    tintide::sim::TideSim sim(7u);
    tintide::AppConfig cfg{};
    cfg.enableShoreline = false;

    tintide::DesktopSnapshot snap{};
    snap.hasMaximizedWindow = false;
    tintide::RenderFrame frame{};

    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps);
}

void TestPigmentPresetSwapStateMachine() {
    tintide::sim::PigmentSim pigment(1337u);
    tintide::AppConfig cfg{};
    tintide::RenderFrame frame{};

    pigment.Step(1.0f / 60.0f, cfg, frame);
    TINTIDE_EXPECT(frame.swapT >= 0.999f);

    pigment.SetTargetPreset("dark");
    TINTIDE_EXPECT(pigment.SwapProgress() == 0.0f);

    for (int i = 0; i < 60; ++i) {
        pigment.Step(1.0f / 60.0f, cfg, frame);
    }
    TINTIDE_EXPECT(frame.swapT > 0.25f && frame.swapT < 0.95f);

    // Mid-swap re-trigger should keep continuity without NaN
    pigment.SetTargetPreset("warm");
    TINTIDE_EXPECT(pigment.SwapProgress() == 0.0f);
    for (int i = 0; i < 300; ++i) {
        pigment.Step(1.0f / 60.0f, cfg, frame);
    }
    TINTIDE_EXPECT(frame.swapT >= 0.999f);
    TINTIDE_EXPECT(std::isfinite(frame.nextWin.r) && frame.nextWin.r > 0.9f);
}

} // namespace

int main() {
    TestTideRiseAndFallScaffold();
    TestSleepTierWhenShorelineDisabled();
    TestPigmentPresetSwapStateMachine();

    if (gFailures == 0) {
        std::cout << "[PASS] All tintide_sim scaffold tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << gFailures << " assertion(s) failed.\n";
    return 1;
}
