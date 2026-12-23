#include "render/river_constants.hpp"
#include "sim/pigment_sim.hpp"
#include "sim/tide_sim.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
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

float ModularDistanceUnit(float a, float b) {
    const float diff = std::abs(a - b);
    return std::min(diff, 1.0f - diff);
}

void AssertFrameFiniteAndBounded(const tintide::RenderFrame& frame) {
    TINTIDE_EXPECT(std::isfinite(frame.maxTide) && frame.maxTide >= 0.0f && frame.maxTide <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.avgTide) && frame.avgTide >= 0.0f && frame.avgTide <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.avgVelocity) && frame.avgVelocity >= 0.0f);
    TINTIDE_EXPECT(std::isfinite(frame.simTime) && frame.simTime >= 0.0f);
    TINTIDE_EXPECT(std::isfinite(frame.attached) && frame.attached >= 0.0f && frame.attached <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.shorelineSmooth) && frame.shorelineSmooth >= 0.0f && frame.shorelineSmooth <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.swapT) && frame.swapT >= 0.0f && frame.swapT <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.pigmentInT) && frame.pigmentInT >= 0.0f && frame.pigmentInT <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.pigmentOutT) && frame.pigmentOutT >= 0.0f && frame.pigmentOutT <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.pigmentOutPeak) && frame.pigmentOutPeak >= 0.0f && frame.pigmentOutPeak <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.secPigmentInT) && frame.secPigmentInT >= 0.0f && frame.secPigmentInT <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.secPigmentOutT) && frame.secPigmentOutT >= 0.0f && frame.secPigmentOutT <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.secPigmentOutPeak) && frame.secPigmentOutPeak >= 0.0f && frame.secPigmentOutPeak <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.dualSplitWeight) && frame.dualSplitWeight >= 0.0f && frame.dualSplitWeight <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.dualSplitDive) && frame.dualSplitDive >= 0.0f && frame.dualSplitDive <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.splitBoundaryX) && frame.splitBoundaryX >= 0.0f && frame.splitBoundaryX <= 1.0f);
    TINTIDE_EXPECT(std::isfinite(frame.windowPigmentPresence) && frame.windowPigmentPresence >= 0.0f && frame.windowPigmentPresence <= 1.0f);
    for (const auto& l : frame.primaryLayers) {
        TINTIDE_EXPECT(std::isfinite(l.inProgress) && l.inProgress >= 0.0f && l.inProgress <= 1.0f);
        TINTIDE_EXPECT(std::isfinite(l.outProgress) && l.outProgress >= 0.0f && l.outProgress <= 1.0f);
        TINTIDE_EXPECT(std::isfinite(l.seed));
    }
    for (const auto& l : frame.secondaryLayers) {
        TINTIDE_EXPECT(std::isfinite(l.inProgress) && l.inProgress >= 0.0f && l.inProgress <= 1.0f);
        TINTIDE_EXPECT(std::isfinite(l.outProgress) && l.outProgress >= 0.0f && l.outProgress <= 1.0f);
        TINTIDE_EXPECT(std::isfinite(l.seed));
    }
}

void TestFullscreenRiseAndNonRewindingInterrupt() {
    tintide::sim::TideSim sim(42u);
    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    tintide::RenderFrame frame{};

    // Rise toward fullscreen and sample spatial non-uniformity mid-surge
    snap.hasMaximizedWindow = true;
    std::array<float, tintide::kTideSampleCount> midRiseProfile{};
    bool capturedMidRise = false;
    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
        if (!capturedMidRise && frame.avgTide >= 0.45f) {
            midRiseProfile = sim.HeightField();
            capturedMidRise = true;
        }
    }
    TINTIDE_EXPECT(capturedMidRise);
    const auto [minIt, maxIt] = std::minmax_element(midRiseProfile.begin(), midRiseProfile.end());
    TINTIDE_EXPECT((*maxIt - *minIt) > 0.05f); // Organic wave variation, not a flat mechanical bar
    TINTIDE_EXPECT(frame.maxTide > 0.96f);
    TINTIDE_EXPECT(frame.avgTide > 0.90f);
    TINTIDE_EXPECT(frame.attached > 0.95f);
    TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 1] > 200); // Channel G localWinIn populated
    TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 2] > 200); // Channel B localAttach populated for fullscreen
    AssertFrameFiniteAndBounded(frame);

    // Trigger recession: drain center must differ from swell center (non-rewinding)
    const float swellBeforeDrain = sim.SwellCenter();
    snap.hasMaximizedWindow = false;
    sim.Step(1.0f / 60.0f, snap, cfg, frame);
    TINTIDE_EXPECT(ModularDistanceUnit(sim.DrainCenter(), swellBeforeDrain) >= 0.25f);

    // Recede to ~0.45 avgTide and compare spatial profile with rising profile at same avgTide
    std::array<float, tintide::kTideSampleCount> midFallProfile{};
    bool capturedMidFall = false;
    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
        if (!capturedMidFall && frame.avgTide <= 0.48f) {
            midFallProfile = sim.HeightField();
            capturedMidFall = true;
            break;
        }
    }
    TINTIDE_EXPECT(capturedMidFall);
    float maxProfileDiff = 0.0f;
    for (std::size_t i = 0; i < tintide::kTideSampleCount; ++i) {
        maxProfileDiff = std::max(maxProfileDiff, std::abs(midRiseProfile[i] - midFallProfile[i]));
    }
    TINTIDE_EXPECT(maxProfileDiff > 0.03f); // Must not rewind along the exact same rise trajectory
    TINTIDE_EXPECT(frame.attached < 0.25f); // Top edge releases quickly on leaving fullscreen

    // Interrupt mid-recession back to fullscreen: swellCenter must refresh and height stays continuous
    const float avgBeforeInterrupt = frame.avgTide;
    const float prevSwell = sim.SwellCenter();
    snap.hasMaximizedWindow = true;
    sim.Step(1.0f / 60.0f, snap, cfg, frame);
    TINTIDE_EXPECT(ModularDistanceUnit(sim.SwellCenter(), prevSwell) >= 0.25f);
    TINTIDE_EXPECT(std::abs(frame.avgTide - avgBeforeInterrupt) < 0.08f); // Continuous inertia, no snap

    // Finally drain completely to desktop
    snap.hasMaximizedWindow = false;
    for (int i = 0; i < 360; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    TINTIDE_EXPECT(frame.maxTide < 0.03f);
    TINTIDE_EXPECT(frame.mouseEnergy == 0.0f);
    AssertFrameFiniteAndBounded(frame);
}

void TestShorelineToggleAndAdaptiveFrameTiers() {
    tintide::sim::TideSim sim(7u);
    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    tintide::RenderFrame frame{};

    // Pure desktop with shoreline ON: settles to Calm30Fps (never Sleep0Fps)
    cfg.enableShoreline = true;
    snap.hasMaximizedWindow = false;
    for (int i = 0; i < 120; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    TINTIDE_EXPECT(frame.shorelineSmooth > 0.99f);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);

    // Zero-height shoreline range (0..0px) on pure desktop also fades out and sleeps at 0 fps
    cfg.enableShoreline = true;
    cfg.shorelineMinPx = 0;
    cfg.shorelineMaxPx = 0;
    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    TINTIDE_EXPECT(frame.shorelineSmooth < 0.001f);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps);

    // Disable shoreline on pure desktop: smoothly fades to 0 and enters Sleep0Fps
    cfg.shorelineMaxPx = 5;
    cfg.enableShoreline = false;
    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    TINTIDE_EXPECT(frame.shorelineSmooth < 0.001f);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps);

    // Waking up from Sleep0Fps when a window maximizes must immediately enter Active60Fps
    snap.hasMaximizedWindow = true;
    sim.Step(1.0f / 60.0f, snap, cfg, frame);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Active60Fps);

    // Suppression (lock screen / fullscreen game / pause) immediately forces Sleep0Fps
    snap.isSuppressed = true;
    sim.Step(1.0f / 60.0f, snap, cfg, frame);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps);
}

void TestLocalizedWindowDipDepthMapping() {
    tintide::sim::TideSim sim(101u);
    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    tintide::RenderFrame frame{};

    // 1. Shallow dip (~22% of 46px taskbar): water stays below window bottom -> zero window pigment
    tintide::DippedWindow win{};
    win.left = 0.35f;
    win.right = 0.65f;
    win.penetrationPx = 10.0f;
    win.taskbarHeightPx = 46.0f;
    snap.dippedWindows.push_back(win);

    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    const float shallowCenter = sim.SampleTideAt(0.50f);
    TINTIDE_EXPECT(shallowCenter > 0.06f && shallowCenter < 0.35f);
    TINTIDE_EXPECT(sim.SampleTideAt(0.05f) < 0.04f);
    TINTIDE_EXPECT(sim.SampleTideAt(0.95f) < 0.04f);
    TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 1] == 0); // Strictly zero window pigment before touching water
    TINTIDE_EXPECT(!frame.hasWindowPigmentSource);
    TINTIDE_EXPECT(frame.attached < 0.01f);

    // 2. Partial submerged dip (~74% of taskbar): tide rises strongly but NOT 100% full yet;
    // water exceeds winBottomY (~0.26) -> partial window pigment flows in.
    snap.dippedWindows[0].penetrationPx = 34.0f;
    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    const float midDeepCenter = sim.SampleTideAt(0.50f);
    const float midDeepPigment = sim.SampleWindowPigmentAt(0.50f);
    TINTIDE_EXPECT(midDeepCenter > 0.65f && midDeepCenter < 0.90f);
    TINTIDE_EXPECT(midDeepPigment > 0.25f && midDeepPigment < 0.85f);
    TINTIDE_EXPECT(frame.hasWindowPigmentSource);

    // 3. Full bottom dip (penPx == tbH, bottom edge reaches screen bottom): tide fills ~100% & pigment reaches max
    snap.dippedWindows[0].penetrationPx = 46.0f;
    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    const float fullBottomCenter = sim.SampleTideAt(0.50f);
    TINTIDE_EXPECT(fullBottomCenter > 0.92f);
    TINTIDE_EXPECT(sim.SampleTideAt(0.05f) < 0.05f);
    TINTIDE_EXPECT(sim.SampleTideAt(0.95f) < 0.05f);
    TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 1] > 220); // Channel G localWinIn reaches full max
    TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 2] == 0);  // Channel B localAttach stays 0 for floating window
    TINTIDE_EXPECT(frame.attached < 0.01f);
}

void TestShallowNotSubmergedDoesNotTriggerBowWave() {
    tintide::sim::TideSim sim(202u);
    tintide::AppConfig cfg{};
    cfg.enableBowWave = true;

    tintide::DesktopSnapshot snap{};
    tintide::DippedWindow win{};
    win.left = 0.25f;
    win.right = 0.55f;
    win.penetrationPx = 6.0f; // winBottomY = 1 - 6/46 ≈ 0.87, far above initial tide 0.0
    win.taskbarHeightPx = 46.0f;
    win.vxNormalized = 0.55f;
    win.vyPixels = 0.0f;
    snap.dippedWindows.push_back(win);

    tintide::RenderFrame frame{};
    for (int i = 0; i < 30; ++i) {
        const auto stats = sim.Step(1.0f / 60.0f, snap, cfg, frame);
        TINTIDE_EXPECT(!stats.bowWaveActive);
        TINTIDE_EXPECT(stats.maxBowStrength == 0.0f);
    }
}

void TestSubmergedBowWavePilingAndLiftCancellation() {
    tintide::sim::TideSim simWithBow(303u);
    tintide::sim::TideSim simWithoutBow(303u);

    tintide::AppConfig cfgWithBow{};
    cfgWithBow.enableBowWave = true;
    tintide::AppConfig cfgNoBow{};
    cfgNoBow.enableBowWave = false;

    tintide::DesktopSnapshot snap{};
    tintide::DippedWindow win{};
    win.left = 0.25f;
    win.right = 0.55f;
    win.penetrationPx = 36.0f; // winBottomY ≈ 0.217, penTarget ≈ 0.877 -> deeply submerged
    win.taskbarHeightPx = 46.0f;
    snap.dippedWindows.push_back(win);

    tintide::RenderFrame frameWithBow{};
    tintide::RenderFrame frameNoBow{};
    for (int i = 0; i < 180; ++i) {
        simWithBow.Step(1.0f / 60.0f, snap, cfgWithBow, frameWithBow);
        simWithoutBow.Step(1.0f / 60.0f, snap, cfgNoBow, frameNoBow);
    }
    TINTIDE_EXPECT(simWithBow.SampleTideAt(0.55f) > 0.50f);

    const float vx = 0.45f;
    const float dt = 1.0f / 60.0f;
    tintide::sim::TideStats lastWithBow{};
    tintide::sim::TideStats lastNoBow{};
    for (int i = 0; i < 20; ++i) {
        snap.dippedWindows[0].left += vx * dt;
        snap.dippedWindows[0].right += vx * dt;
        snap.dippedWindows[0].vxNormalized = vx;
        snap.dippedWindows[0].vyPixels = 0.0f;

        lastWithBow = simWithBow.Step(dt, snap, cfgWithBow, frameWithBow);
        lastNoBow = simWithoutBow.Step(dt, snap, cfgNoBow, frameNoBow);
    }

    const float leadEdgeX = snap.dippedWindows[0].right;
    const float leadAheadX = leadEdgeX + 0.035f;
    const float trailEdgeX = snap.dippedWindows[0].left;
    const float trailWakeX = trailEdgeX - 0.06f;
    TINTIDE_EXPECT(lastWithBow.bowWaveActive);
    TINTIDE_EXPECT(lastWithBow.bowDirection > 0.5f);
    TINTIDE_EXPECT(lastWithBow.maxBowStrength > 0.45f);
    TINTIDE_EXPECT(!lastNoBow.bowWaveActive);
    TINTIDE_EXPECT(simWithBow.SampleTideAt(leadEdgeX) > simWithoutBow.SampleTideAt(leadEdgeX) + 0.08f);
    TINTIDE_EXPECT(simWithBow.SampleTideAt(leadAheadX) > simWithoutBow.SampleTideAt(leadAheadX) + 0.03f);
    // Trailing edge and vacated wake must ebb at normal speed without bow-wave drag.
    TINTIDE_EXPECT(std::abs(simWithBow.SampleTideAt(trailEdgeX) - simWithoutBow.SampleTideAt(trailEdgeX)) < 0.015f);
    TINTIDE_EXPECT(std::abs(simWithBow.SampleTideAt(trailWakeX) - simWithoutBow.SampleTideAt(trailWakeX)) < 0.015f);

    // Mirror test: moving left must pile water ahead of left edge while leaving right trailing wake unaffected.
    {
        tintide::sim::TideSim leftWithBow(304u);
        tintide::sim::TideSim leftWithoutBow(304u);
        tintide::DesktopSnapshot leftSnap{};
        tintide::DippedWindow leftWin{};
        leftWin.left = 0.45f;
        leftWin.right = 0.75f;
        leftWin.penetrationPx = 36.0f;
        leftWin.taskbarHeightPx = 46.0f;
        leftSnap.dippedWindows.push_back(leftWin);

        tintide::RenderFrame fBow{};
        tintide::RenderFrame fNoBow{};
        for (int i = 0; i < 180; ++i) {
            leftWithBow.Step(dt, leftSnap, cfgWithBow, fBow);
            leftWithoutBow.Step(dt, leftSnap, cfgNoBow, fNoBow);
        }
        const float leftVx = -0.45f;
        tintide::sim::TideStats leftMoveStats{};
        for (int i = 0; i < 20; ++i) {
            leftSnap.dippedWindows[0].left += leftVx * dt;
            leftSnap.dippedWindows[0].right += leftVx * dt;
            leftSnap.dippedWindows[0].vxNormalized = leftVx;
            leftSnap.dippedWindows[0].vyPixels = 0.0f;
            leftMoveStats = leftWithBow.Step(dt, leftSnap, cfgWithBow, fBow);
            leftWithoutBow.Step(dt, leftSnap, cfgNoBow, fNoBow);
        }
        const float lLeadX = leftSnap.dippedWindows[0].left;
        const float lLeadAheadX = lLeadX - 0.035f;
        const float lTrailX = leftSnap.dippedWindows[0].right;
        const float lTrailWakeX = lTrailX + 0.06f;
        TINTIDE_EXPECT(leftMoveStats.bowWaveActive);
        TINTIDE_EXPECT(leftMoveStats.bowDirection < -0.5f);
        TINTIDE_EXPECT(leftWithBow.SampleTideAt(lLeadX) > leftWithoutBow.SampleTideAt(lLeadX) + 0.08f);
        TINTIDE_EXPECT(leftWithBow.SampleTideAt(lLeadAheadX) > leftWithoutBow.SampleTideAt(lLeadAheadX) + 0.03f);
        TINTIDE_EXPECT(std::abs(leftWithBow.SampleTideAt(lTrailX) - leftWithoutBow.SampleTideAt(lTrailX)) < 0.015f);
        TINTIDE_EXPECT(std::abs(leftWithBow.SampleTideAt(lTrailWakeX) - leftWithoutBow.SampleTideAt(lTrailWakeX)) < 0.015f);
    }

    snap.dippedWindows[0].vxNormalized = -0.45f;
    snap.dippedWindows[0].vyPixels = 0.0f;
    const auto leftStats = simWithBow.Step(dt, snap, cfgWithBow, frameWithBow);
    TINTIDE_EXPECT(leftStats.bowWaveActive);
    TINTIDE_EXPECT(leftStats.bowDirection < -0.5f);

    snap.dippedWindows[0].vxNormalized = 0.45f;
    snap.dippedWindows[0].vyPixels = -30.0f;
    const auto mildLiftStats = simWithBow.Step(dt, snap, cfgWithBow, frameWithBow);
    TINTIDE_EXPECT(mildLiftStats.maxBowStrength < lastWithBow.maxBowStrength);

    snap.dippedWindows[0].vyPixels = -65.0f;
    const auto strongLiftStats = simWithBow.Step(dt, snap, cfgWithBow, frameWithBow);
    TINTIDE_EXPECT(!strongLiftStats.bowWaveActive);
    TINTIDE_EXPECT(strongLiftStats.maxBowStrength == 0.0f);
}

void TestMultiWindowDippedMerge() {
    tintide::sim::TideSim sim(404u);
    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    tintide::RenderFrame frame{};

    tintide::DippedWindow leftWin{};
    leftWin.left = 0.08f;
    leftWin.right = 0.28f;
    leftWin.penetrationPx = 46.0f; // Full bottom depth
    leftWin.taskbarHeightPx = 46.0f;

    tintide::DippedWindow rightWin{};
    rightWin.left = 0.70f;
    rightWin.right = 0.90f;
    rightWin.penetrationPx = 23.0f; // Half depth (~0.50 target)
    rightWin.taskbarHeightPx = 46.0f;

    snap.dippedWindows.push_back(leftWin);
    snap.dippedWindows.push_back(rightWin);

    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }

    const float leftPeak = sim.SampleTideAt(0.18f);
    const float midValley = sim.SampleTideAt(0.49f);
    const float rightPeak = sim.SampleTideAt(0.80f);

    TINTIDE_EXPECT(leftPeak > 0.90f);
    TINTIDE_EXPECT(rightPeak > 0.35f && rightPeak < leftPeak - 0.25f);
    TINTIDE_EXPECT(midValley < 0.12f);

    // Add a third overlapping deeper window over rightWin: rises smoothly to full without exceeding 1.0
    tintide::DippedWindow overlapWin{};
    overlapWin.left = 0.65f;
    overlapWin.right = 0.85f;
    overlapWin.penetrationPx = 50.0f;
    overlapWin.taskbarHeightPx = 46.0f;
    snap.dippedWindows.push_back(overlapWin);

    for (int i = 0; i < 240; ++i) {
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    TINTIDE_EXPECT(sim.SampleTideAt(0.76f) > 0.90f);
    AssertFrameFiniteAndBounded(frame);
}

void TestSubstepConsistencyAndExtremeStability() {
    tintide::sim::TideSim sim60(505u);
    tintide::sim::TideSim sim30(505u);
    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    snap.hasMaximizedWindow = true;

    tintide::RenderFrame frame60{};
    tintide::RenderFrame frame30{};
    for (int i = 0; i < 60; ++i) {
        sim60.Step(1.0f / 60.0f, snap, cfg, frame60);
    }
    for (int i = 0; i < 30; ++i) {
        sim30.Step(1.0f / 30.0f, snap, cfg, frame30);
    }
    TINTIDE_EXPECT(std::abs(frame60.avgTide - frame30.avgTide) < 0.03f);

    tintide::sim::TideSim simExtreme(606u);
    tintide::AppConfig extremeCfg{};
    extremeCfg.laziness = 0.4f;
    extremeCfg.flowSpeed = 1.0f;
    extremeCfg.enableBowWave = true;

    tintide::DesktopSnapshot dipSnap{};
    tintide::DippedWindow fastWin{};
    fastWin.left = 0.20f;
    fastWin.right = 0.50f;
    fastWin.penetrationPx = 48.0f;
    fastWin.taskbarHeightPx = 46.0f;
    fastWin.vxNormalized = 2.0f;
    fastWin.vyPixels = 0.0f;
    dipSnap.dippedWindows.push_back(fastWin);

    tintide::RenderFrame frameExtreme{};
    for (int i = 0; i < 80; ++i) {
        simExtreme.Step(0.05f, dipSnap, extremeCfg, frameExtreme);
        AssertFrameFiniteAndBounded(frameExtreme);
    }

    dipSnap.dippedWindows[0].vxNormalized = std::numeric_limits<float>::quiet_NaN();
    simExtreme.Step(std::numeric_limits<float>::quiet_NaN(), dipSnap, extremeCfg, frameExtreme);
    simExtreme.Step(-0.1f, dipSnap, extremeCfg, frameExtreme);
    AssertFrameFiniteAndBounded(frameExtreme);
}

void TestPigmentStreamSheddingStateMachine() {
    tintide::sim::PigmentSim pigment(1337u);
    tintide::AppConfig cfg{};
    tintide::RenderFrame frame{};

    // On pure desktop (no window source), preset update is silent and never flashes streams.
    pigment.SetTargetPreset("dark");
    frame.hasWindowPigmentSource = false;
    frame.windowPigmentPresence = 0.0f;
    frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
    pigment.Step(1.0f / 60.0f, cfg, frame);
    TINTIDE_EXPECT(frame.pigmentInT == 0.0f);
    TINTIDE_EXPECT(frame.pigmentOutT >= 0.999f);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);

    // Steady active window: start settled and trigger A->B color swap
    pigment.Reset("white", true);
    frame.hasWindowPigmentSource = true;
    frame.windowPigmentPresence = 1.0f;
    frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
    pigment.Step(1.0f / 60.0f, cfg, frame);
    TINTIDE_EXPECT(frame.pigmentInT >= 0.999f);
    TINTIDE_EXPECT(frame.pigmentOutT >= 0.999f);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);

    const float seed0 = pigment.CurrSeed();
    pigment.SetTargetPreset("dark");
    TINTIDE_EXPECT(pigment.InProgress() == 0.0f);
    TINTIDE_EXPECT(pigment.OutProgress() == 0.0f);
    TINTIDE_EXPECT(pigment.OutStartStrength() >= 0.999f);
    TINTIDE_EXPECT(pigment.PrevSeed() == seed0);
    TINTIDE_EXPECT(std::abs(pigment.CurrSeed() - seed0) > 0.5f);

    // Halfway through swap: targetFpsTier must be promoted to Active60Fps & use live spatial mask
    for (int i = 0; i < 60; ++i) {
        frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
        pigment.Step(1.0f / 60.0f, cfg, frame);
    }
    TINTIDE_EXPECT(frame.pigmentInT > 0.25f && frame.pigmentInT < 0.95f);
    TINTIDE_EXPECT(frame.pigmentOutT > 0.25f && frame.pigmentOutT < 0.95f);
    TINTIDE_EXPECT(frame.pigmentOutUseLiveMask);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Active60Fps);

    // Mid-swap re-trigger to warm: NO muddy color blending & NO progress reset!
    // Slot 0 (white) keeps its exact outProgress & seed; Slot 1 (dark) transitions in-place to OutSwap
    // preserving its exact reached inProgress & pure dark color; Slot 2 (warm) arrives cleanly from 0.
    const float whiteOutBefore = pigment.Layers()[0].outProgress;
    const float darkInBefore = pigment.Layers()[1].inProgress;
    const float darkSeedBefore = pigment.Layers()[1].seed;
    const tintide::WindowPalette whitePal = tintide::ResolvePresetPalette("white");
    const tintide::WindowPalette darkPal = tintide::ResolvePresetPalette("dark");
    const tintide::WindowPalette warmPal = tintide::ResolvePresetPalette("warm");

    pigment.SetTargetPreset("warm");
    TINTIDE_EXPECT(pigment.ActiveLayerCount() == 3);
    TINTIDE_EXPECT(pigment.Layers()[0].mode == tintide::PigmentLayerMode::OutSwap);
    TINTIDE_EXPECT(std::abs(pigment.Layers()[0].outProgress - whiteOutBefore) < 1e-5f);
    TINTIDE_EXPECT(std::abs(pigment.Layers()[0].winRgb.r - whitePal.winRgb.r) < 1e-4f);
    TINTIDE_EXPECT(pigment.Layers()[1].mode == tintide::PigmentLayerMode::OutSwap);
    TINTIDE_EXPECT(pigment.Layers()[1].outProgress == 0.0f);
    TINTIDE_EXPECT(std::abs(pigment.Layers()[1].inProgress - darkInBefore) < 1e-5f);
    TINTIDE_EXPECT(pigment.Layers()[1].enteredViaSwap);
    TINTIDE_EXPECT(pigment.Layers()[1].seed == darkSeedBefore);
    TINTIDE_EXPECT(std::abs(pigment.Layers()[1].winRgb.r - darkPal.winRgb.r) < 1e-4f);
    TINTIDE_EXPECT(pigment.Layers()[2].mode == tintide::PigmentLayerMode::ActiveSwap);
    TINTIDE_EXPECT(pigment.Layers()[2].inProgress == 0.0f);
    TINTIDE_EXPECT(std::abs(pigment.Layers()[2].winRgb.r - warmPal.winRgb.r) < 1e-4f);
    TINTIDE_EXPECT(std::abs(pigment.Layers()[2].seed - darkSeedBefore) > 0.5f);

    pigment.Step(1.0f / 60.0f, cfg, frame);
    TINTIDE_EXPECT(frame.primaryLayers[0].outProgress > whiteOutBefore);
    TINTIDE_EXPECT(frame.primaryLayers[1].outProgress > 0.0f && frame.primaryLayers[1].outProgress < 0.05f);
    TINTIDE_EXPECT(frame.primaryLayers[2].inProgress > 0.0f && frame.primaryLayers[2].inProgress < 0.05f);
    AssertFrameFiniteAndBounded(frame);

    // Higher flowSpeed completes A->B swap faster
    tintide::sim::PigmentSim slowPigment(99u);
    tintide::sim::PigmentSim fastPigment(99u);
    slowPigment.Reset("white", true);
    fastPigment.Reset("white", true);
    tintide::AppConfig slowCfg{};
    slowCfg.flowSpeed = 0.15f;
    tintide::AppConfig fastCfg{};
    fastCfg.flowSpeed = 0.95f;
    slowPigment.SetTargetPreset("mint");
    fastPigment.SetTargetPreset("mint");

    tintide::RenderFrame slowFrame{};
    tintide::RenderFrame fastFrame{};
    slowFrame.hasWindowPigmentSource = true;
    slowFrame.windowPigmentPresence = 1.0f;
    fastFrame.hasWindowPigmentSource = true;
    fastFrame.windowPigmentPresence = 1.0f;
    for (int i = 0; i < 60; ++i) {
        slowPigment.Step(1.0f / 60.0f, slowCfg, slowFrame);
        fastPigment.Step(1.0f / 60.0f, fastCfg, fastFrame);
    }
    TINTIDE_EXPECT(fastFrame.pigmentInT > slowFrame.pigmentInT + 0.15f);

    // Direct custom palette overload (Stage 2 WGC readiness) & duplicate suppression
    const tintide::WindowPalette customPal{
        tintide::RgbColor{0.25f, 0.55f, 0.45f},
        tintide::RgbColor{0.35f, 0.65f, 0.55f}
    };
    fastPigment.SetTargetPalette(customPal);
    TINTIDE_EXPECT(fastPigment.InProgress() == 0.0f);
    for (int i = 0; i < 180; ++i) {
        fastPigment.Step(1.0f / 60.0f, fastCfg, fastFrame);
    }
    TINTIDE_EXPECT(fastFrame.pigmentInT >= 0.999f);
    fastPigment.SetTargetPalette(customPal);
    TINTIDE_EXPECT(fastPigment.InProgress() >= 0.999f);
}

void TestScreenEdgeFlushSnappedWindows() {
    tintide::AppConfig cfg{};

    // Left-half snapped window [0.0, 0.5] reaches full height flush at x = 0.0 without edge dip.
    {
        tintide::sim::TideSim sim(701u);
        tintide::DesktopSnapshot snap{};
        tintide::DippedWindow leftSnap{};
        leftSnap.left = 0.0f;
        leftSnap.right = 0.50f;
        leftSnap.penetrationPx = 48.0f;
        leftSnap.taskbarHeightPx = 48.0f;
        leftSnap.isSnapped = true;
        snap.dippedWindows.push_back(leftSnap);

        tintide::RenderFrame frame{};
        for (int i = 0; i < 240; ++i) {
            sim.Step(1.0f / 60.0f, snap, cfg, frame);
        }
        TINTIDE_EXPECT(sim.SampleTideAt(0.0f) > 0.97f);
        TINTIDE_EXPECT(sim.SampleTideAt(0.25f) > 0.97f);
        TINTIDE_EXPECT(sim.SampleTideAt(0.85f) < 0.05f);
        TINTIDE_EXPECT(frame.tideTexBytes[0 * 4 + 1] > 200); // G channel localWinIn at screen left edge
        TINTIDE_EXPECT(frame.tideTexBytes[0 * 4 + 2] > 200); // B channel localAttach populated for snapped window
        TINTIDE_EXPECT(frame.tideTexBytes[55 * 4 + 2] == 0); // B channel stays 0 outside snapped span
        AssertFrameFiniteAndBounded(frame);
    }

    // Right-half snapped window [0.5, 1.0] reaches full height flush at x = 1.0 without edge dip.
    {
        tintide::sim::TideSim sim(702u);
        tintide::DesktopSnapshot snap{};
        tintide::DippedWindow rightSnap{};
        rightSnap.left = 0.50f;
        rightSnap.right = 1.0f;
        rightSnap.penetrationPx = 48.0f;
        rightSnap.taskbarHeightPx = 48.0f;
        rightSnap.isSnapped = true;
        snap.dippedWindows.push_back(rightSnap);

        tintide::RenderFrame frame{};
        for (int i = 0; i < 240; ++i) {
            sim.Step(1.0f / 60.0f, snap, cfg, frame);
        }
        TINTIDE_EXPECT(sim.SampleTideAt(1.0f) > 0.97f);
        TINTIDE_EXPECT(sim.SampleTideAt(0.75f) > 0.97f);
        TINTIDE_EXPECT(sim.SampleTideAt(0.15f) < 0.05f);
        const std::size_t lastIdx = (tintide::kTideSampleCount - 1) * 4;
        TINTIDE_EXPECT(frame.tideTexBytes[lastIdx + 1] > 200);
        TINTIDE_EXPECT(frame.tideTexBytes[lastIdx + 2] > 200);
        TINTIDE_EXPECT(frame.tideTexBytes[8 * 4 + 2] == 0);
        AssertFrameFiniteAndBounded(frame);
    }
}

void TestFullscreenPureWallpaperRiseAndStaggeredPigmentInflow() {
    tintide::sim::TideSim tide(801u);
    tintide::sim::PigmentSim pigment(802u);
    pigment.Reset("dark", false);

    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    snap.hasMaximizedWindow = true;
    tintide::RenderFrame frame{};

    bool sawPureWallpaperRise = false;
    bool sawMidInflow = false;

    for (int i = 0; i < 260; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);
        AssertFrameFiniteAndBounded(frame);

        if (frame.maxTide > 0.10f && frame.maxTide < 0.44f) {
            sawPureWallpaperRise = true;
            TINTIDE_EXPECT(frame.windowPigmentPresence == 0.0f);
            TINTIDE_EXPECT(frame.pigmentInT == 0.0f);
            TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 1] == 0);
        }
        if (frame.pigmentInT > 0.20f && frame.pigmentInT < 0.85f) {
            sawMidInflow = true;
        }
    }

    TINTIDE_EXPECT(sawPureWallpaperRise);
    TINTIDE_EXPECT(sawMidInflow);
    TINTIDE_EXPECT(frame.windowPigmentPresence > 0.95f);
    TINTIDE_EXPECT(frame.pigmentInT >= 0.999f);
    TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 1] > 240);
}

void TestFullscreenExitFastOutflowAndLazinessScaling() {
    auto runExitMeasurement = [](float laziness, int& outClearFrames, float& outAvgTideWhenCleared) {
        tintide::sim::TideSim tide(901u);
        tintide::sim::PigmentSim pigment(902u);
        pigment.Reset("dark", false);

        tintide::AppConfig cfg{};
        cfg.laziness = laziness;
        tintide::DesktopSnapshot snap{};
        snap.hasMaximizedWindow = true;
        tintide::RenderFrame frame{};

        for (int i = 0; i < 360; ++i) {
            tide.Step(1.0f / 60.0f, snap, cfg, frame);
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }
        TINTIDE_EXPECT(frame.pigmentInT >= 0.999f);

        // Leave fullscreen
        snap.hasMaximizedWindow = false;
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);

        // First frame after exit: G cleared, A snapshotted full, outgoing starts smoothly from peak 1.0
        TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 1] == 0);
        TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 3] > 220);
        TINTIDE_EXPECT(frame.pigmentOutPeak >= 0.99f);
        TINTIDE_EXPECT(!frame.pigmentOutUseLiveMask);
        TINTIDE_EXPECT(frame.pigmentOutT < 0.25f);

        outClearFrames = 0;
        outAvgTideWhenCleared = 0.0f;
        for (int f = 1; f < 300; ++f) {
            tide.Step(1.0f / 60.0f, snap, cfg, frame);
            pigment.Step(1.0f / 60.0f, cfg, frame);
            if (frame.pigmentOutT >= 0.999f) {
                outClearFrames = f;
                outAvgTideWhenCleared = frame.avgTide;
                break;
            }
        }
    };

    int fastFrames = 0;
    float fastTideAtClear = 0.0f;
    runExitMeasurement(0.4f, fastFrames, fastTideAtClear);

    int defaultFrames = 0;
    float defaultTideAtClear = 0.0f;
    runExitMeasurement(1.0f, defaultFrames, defaultTideAtClear);

    int slowFrames = 0;
    float slowTideAtClear = 0.0f;
    runExitMeasurement(1.6f, slowFrames, slowTideAtClear);

    // Pigment clears well before tide finishes receding in all laziness presets,
    // and outflow duration scales strictly with laziness (not hardcoded seconds).
    TINTIDE_EXPECT(fastFrames > 5 && defaultFrames > fastFrames + 12 && slowFrames > defaultFrames + 12);
    TINTIDE_EXPECT(fastTideAtClear > 0.35f);
    TINTIDE_EXPECT(defaultTideAtClear > 0.35f);
    TINTIDE_EXPECT(slowTideAtClear > 0.35f);
}

void TestMidInflowExitContinuity() {
    tintide::sim::TideSim tide(1001u);
    tintide::sim::PigmentSim pigment(1002u);
    pigment.Reset("dark", false);

    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    snap.hasMaximizedWindow = true;
    tintide::RenderFrame frame{};

    float capturedInT = 0.0f;
    for (int i = 0; i < 200; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);
        if (frame.pigmentInT >= 0.45f) {
            capturedInT = frame.pigmentInT;
            break;
        }
    }
    TINTIDE_EXPECT(capturedInT >= 0.45f && capturedInT < 0.85f);

    // Abort mid-inflow -> exit immediately: outgoing peak must match captured inflow with zero pop
    snap.hasMaximizedWindow = false;
    tide.Step(1.0f / 60.0f, snap, cfg, frame);
    pigment.Step(1.0f / 60.0f, cfg, frame);

    TINTIDE_EXPECT(std::abs(frame.pigmentOutPeak - capturedInT) < 0.05f);
    TINTIDE_EXPECT(frame.pigmentInT == 0.0f);
    TINTIDE_EXPECT(frame.pigmentOutT < 0.15f);
    TINTIDE_EXPECT(frame.tideTexBytes[32 * 4 + 3] > 20); // Spatial out mask captured partial inflow field
    AssertFrameFiniteAndBounded(frame);
}

void TestFloatingWindowSymmetricSlopeAndWidthScaling() {
    auto runWithSlope = [](float slopeWidth, float& outCenterTide, float& outLeftTide, float& outRightTide,
                           float& outCenterPigment, float& outLeftPigment, float& outRightPigment,
                           float& outFarLeftPigment, float& outFarRightPigment) {
        tintide::sim::TideSim tide(1101u);
        tintide::AppConfig cfg{};
        cfg.tideSlopeWidth = slopeWidth;
        tintide::DesktopSnapshot snap{};

        tintide::DippedWindow win{};
        win.left = 0.40f;
        win.right = 0.60f;
        win.penetrationPx = 46.0f;
        win.taskbarHeightPx = 46.0f;
        snap.dippedWindows.push_back(win);

        tintide::RenderFrame frame{};
        for (int i = 0; i < 240; ++i) {
            tide.Step(1.0f / 60.0f, snap, cfg, frame);
        }

        outCenterTide = tide.SampleTideAt(0.50f);
        outLeftTide = tide.SampleTideAt(0.36f);
        outRightTide = tide.SampleTideAt(0.64f);
        outCenterPigment = tide.SampleWindowPigmentAt(0.50f);
        outLeftPigment = tide.SampleWindowPigmentAt(0.36f);
        outRightPigment = tide.SampleWindowPigmentAt(0.64f);
        outFarLeftPigment = tide.SampleWindowPigmentAt(0.03f);
        outFarRightPigment = tide.SampleWindowPigmentAt(0.97f);
    };

    float defCenterT = 0.0f, defLeftT = 0.0f, defRightT = 0.0f;
    float defCenterP = 0.0f, defLeftP = 0.0f, defRightP = 0.0f, defFarLP = 0.0f, defFarRP = 0.0f;
    runWithSlope(1.0f, defCenterT, defLeftT, defRightT, defCenterP, defLeftP, defRightP, defFarLP, defFarRP);

    TINTIDE_EXPECT(defCenterT > 0.94f);
    TINTIDE_EXPECT(defCenterP > 0.90f);
    // Symmetric tide & pigment slopes on both left and right flanks
    TINTIDE_EXPECT(std::abs(defLeftT - defRightT) < 0.03f);
    TINTIDE_EXPECT(std::abs(defLeftP - defRightP) < 0.03f);
    TINTIDE_EXPECT(defLeftT > 0.25f && defRightT > 0.25f);
    TINTIDE_EXPECT(defLeftP > 0.15f && defRightP > 0.15f);
    TINTIDE_EXPECT(defFarLP < 0.005f && defFarRP < 0.005f);

    // Narrow slope (0.4) vs wide slope (2.0): wider slope produces significantly broader flanks
    // while keeping the window center full height.
    float narrowCenterT = 0.0f, narrowLeftT = 0.0f, narrowRightT = 0.0f;
    float narrowCenterP = 0.0f, narrowLeftP = 0.0f, narrowRightP = 0.0f, nFarL = 0.0f, nFarR = 0.0f;
    runWithSlope(0.4f, narrowCenterT, narrowLeftT, narrowRightT, narrowCenterP, narrowLeftP, narrowRightP, nFarL, nFarR);

    float wideCenterT = 0.0f, wideLeftT = 0.0f, wideRightT = 0.0f;
    float wideCenterP = 0.0f, wideLeftP = 0.0f, wideRightP = 0.0f, wFarL = 0.0f, wFarR = 0.0f;
    runWithSlope(2.0f, wideCenterT, wideLeftT, wideRightT, wideCenterP, wideLeftP, wideRightP, wFarL, wFarR);

    TINTIDE_EXPECT(narrowCenterT > 0.94f);
    TINTIDE_EXPECT(wideCenterT > 0.94f);
    TINTIDE_EXPECT(wideLeftT > narrowLeftT + 0.35f);
    TINTIDE_EXPECT(wideRightT > narrowRightT + 0.35f);
    TINTIDE_EXPECT(std::abs(wideLeftT - wideRightT) < 0.03f);
}

void TestSnappedHalfScreenExitSpatialIsolation() {
    tintide::sim::TideSim tide(1201u);
    tintide::sim::PigmentSim pigment(1202u);
    pigment.Reset("dark", false);

    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    tintide::DippedWindow leftSnap{};
    leftSnap.left = 0.0f;
    leftSnap.right = 0.50f;
    leftSnap.penetrationPx = 48.0f;
    leftSnap.taskbarHeightPx = 48.0f;
    leftSnap.isSnapped = true;
    snap.dippedWindows.push_back(leftSnap);

    tintide::RenderFrame frame{};
    for (int i = 0; i < 240; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);
    }
    TINTIDE_EXPECT(frame.pigmentInT >= 0.999f);

    // Un-snap left window: outgoing spatial mask (A channel) must stay on left half, never leaking to far right
    snap.dippedWindows.clear();
    tide.Step(1.0f / 60.0f, snap, cfg, frame);
    pigment.Step(1.0f / 60.0f, cfg, frame);

    TINTIDE_EXPECT(tide.SampleOutMaskAt(0.25f) > 0.85f);
    TINTIDE_EXPECT(tide.SampleOutMaskAt(0.88f) == 0.0f);
    TINTIDE_EXPECT(!frame.pigmentOutUseLiveMask);

    // After wash-out completes, out mask clears cleanly back to 0
    for (int i = 0; i < 120; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);
    }
    TINTIDE_EXPECT(frame.pigmentOutT >= 0.999f);
    TINTIDE_EXPECT(tide.SampleOutMaskAt(0.25f) == 0.0f);
    AssertFrameFiniteAndBounded(frame);
}

void TestLeftEdgeRisesWithoutBoundaryStall() {
    tintide::AppConfig cfg{};
    tintide::DesktopSnapshot snap{};
    snap.hasMaximizedWindow = true;

    // Across multiple random seeds, left edge (x = 0) must rise smoothly alongside the interior
    // rather than stalling far behind due to artificial boundary velocity damping.
    const std::array<std::uint32_t, 4> seeds = {11u, 42u, 137u, 999u};
    float worstLagAtMidRise = 0.0f;
    for (std::uint32_t seed : seeds) {
        tintide::sim::TideSim tide(seed);
        tintide::RenderFrame frame{};
        bool checkedMid = false;
        for (int i = 0; i < 240; ++i) {
            tide.Step(1.0f / 60.0f, snap, cfg, frame);
            if (!checkedMid && frame.avgTide >= 0.55f) {
                const float leftH = tide.SampleTideAt(0.0f);
                worstLagAtMidRise = std::max(worstLagAtMidRise, frame.avgTide - leftH);
                checkedMid = true;
            }
        }
        TINTIDE_EXPECT(checkedMid);
        TINTIDE_EXPECT(tide.SampleTideAt(0.0f) > 0.96f);
        TINTIDE_EXPECT(frame.tideTexBytes[0 * 4 + 2] > 200); // Left edge attaches cleanly once full
        AssertFrameFiniteAndBounded(frame);
    }
    // Previously lagged by >0.35 at mid-rise; with free boundary it stays well within natural wave variation.
    TINTIDE_EXPECT(worstLagAtMidRise < 0.25f);
}

void TestUserPauseGracefulDrainAndResume() {
    tintide::sim::TideSim tide(1301u);
    tintide::sim::PigmentSim pigment(1302u);
    pigment.Reset("dark", false);

    tintide::AppConfig cfg{};
    cfg.enableShoreline = true;
    tintide::DesktopSnapshot snap{};
    snap.hasMaximizedWindow = true;
    tintide::RenderFrame frame{};

    // Reach steady maximized state first
    for (int i = 0; i < 240; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);
    }
    TINTIDE_EXPECT(frame.avgTide > 0.95f);
    TINTIDE_EXPECT(frame.shorelineSmooth > 0.99f);
    TINTIDE_EXPECT(frame.pigmentInT >= 0.999f);

    // User clicks Pause: must NOT snap straight to Sleep0Fps; must gently drain river, pigment & shoreline first
    snap.isUserPaused = true;
    tide.Step(1.0f / 60.0f, snap, cfg, frame);
    pigment.Step(1.0f / 60.0f, cfg, frame);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Active60Fps);
    TINTIDE_EXPECT(frame.avgTide > 0.85f);
    TINTIDE_EXPECT(frame.pigmentOutPeak >= 0.99f);

    bool enteredSleep = false;
    int framesToSleep = 0;
    for (int f = 1; f < 420; ++f) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);
        AssertFrameFiniteAndBounded(frame);
        if (frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps) {
            enteredSleep = true;
            framesToSleep = f;
            break;
        }
    }
    TINTIDE_EXPECT(enteredSleep);
    TINTIDE_EXPECT(framesToSleep > 45); // Takes a real smooth drain, not an instant blank
    TINTIDE_EXPECT(frame.maxTide < 0.001f);
    TINTIDE_EXPECT(frame.shorelineSmooth < 0.001f);
    TINTIDE_EXPECT(frame.pigmentOutT >= 0.999f);

    // User clicks Resume while maximized window is still present: wakes immediately to Active60Fps and rises smoothly
    snap.isUserPaused = false;
    tide.Step(1.0f / 60.0f, snap, cfg, frame);
    pigment.Step(1.0f / 60.0f, cfg, frame);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Active60Fps);

    for (int i = 0; i < 240; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);
    }
    TINTIDE_EXPECT(frame.avgTide > 0.95f);
    TINTIDE_EXPECT(frame.shorelineSmooth > 0.99f);

    // Mid-drain cancel: pausing briefly then resuming keeps height continuous without snapping to 0
    snap.isUserPaused = true;
    for (int i = 0; i < 45; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
        pigment.Step(1.0f / 60.0f, cfg, frame);
    }
    const float midDrainTide = frame.avgTide;
    TINTIDE_EXPECT(midDrainTide > 0.25f && midDrainTide < 0.90f);

    snap.isUserPaused = false;
    tide.Step(1.0f / 60.0f, snap, cfg, frame);
    pigment.Step(1.0f / 60.0f, cfg, frame);
    TINTIDE_EXPECT(std::abs(frame.avgTide - midDrainTide) < 0.08f);
    AssertFrameFiniteAndBounded(frame);
}

void TestWallpaperPaletteLowPassSmoothingAndTauClamping() {
    tintide::AppConfig fastCfg{};
    fastCfg.flowSpeed = 1.0f;
    fastCfg.laziness = 0.4f;
    const float tauFast = tintide::sim::PigmentSim::ComputeWallpaperSmoothingTau(fastCfg);

    tintide::AppConfig defaultCfg{};
    const float tauDefault = tintide::sim::PigmentSim::ComputeWallpaperSmoothingTau(defaultCfg);

    tintide::AppConfig slowCfg{};
    slowCfg.flowSpeed = 0.1f;
    slowCfg.laziness = 1.6f;
    const float tauSlow = tintide::sim::PigmentSim::ComputeWallpaperSmoothingTau(slowCfg);

    TINTIDE_EXPECT(tauFast >= 0.9f && tauFast <= 3.5f);
    TINTIDE_EXPECT(tauDefault >= 1.6f && tauDefault <= 2.0f);
    TINTIDE_EXPECT(tauSlow >= 0.9f && tauSlow <= 3.5f);
    TINTIDE_EXPECT(tauFast < tauDefault && tauDefault < tauSlow);

    tintide::sim::PigmentSim pigment(1401u);
    const tintide::WallpaperPalette initialWp{};
    pigment.ResetWallpaperPalette(initialWp);

    const tintide::WallpaperPalette warmTarget{
        {0.42f, 0.22f, 0.16f},
        {0.62f, 0.36f, 0.24f},
        {0.84f, 0.64f, 0.50f},
        {0.70f, 0.44f, 0.36f},
        {0.92f, 0.78f, 0.60f}
    };
    pigment.SetTargetWallpaperPalette(warmTarget);

    tintide::RenderFrame frame{};
    // After 1 frame: smooth gradual start, never snaps instantly
    pigment.Step(1.0f / 60.0f, defaultCfg, frame);
    TINTIDE_EXPECT(frame.wallpaper.blue.r > initialWp.blue.r && frame.wallpaper.blue.r < warmTarget.blue.r - 0.25f);

    // After ~1.8s (1 time constant): ~63% of the way to target
    for (int i = 0; i < 107; ++i) {
        pigment.Step(1.0f / 60.0f, defaultCfg, frame);
    }
    const float frac1Tau = (frame.wallpaper.blue.r - initialWp.blue.r) / (warmTarget.blue.r - initialWp.blue.r);
    TINTIDE_EXPECT(frac1Tau > 0.55f && frac1Tau < 0.72f);

    // After ~12s: converges cleanly to exact target
    for (int i = 0; i < 720; ++i) {
        pigment.Step(1.0f / 60.0f, defaultCfg, frame);
    }
    TINTIDE_EXPECT(std::abs(frame.wallpaper.blue.r - warmTarget.blue.r) < 0.002f);
    TINTIDE_EXPECT(std::abs(frame.wallpaper.skyMist.r - warmTarget.skyMist.r) < 0.002f);
}

void TestDualSplitSecondaryPigmentSlotIndependenceAndTransitions() {
    tintide::sim::PigmentSim primary(1501u);
    tintide::sim::PigmentSim secondary(1502u);
    primary.Reset("dark", true);
    secondary.Reset("white", false);

    tintide::AppConfig cfg{};
    tintide::RenderFrame frame{};
    frame.hasWindowPigmentSource = true;
    frame.windowPigmentPresence = 1.0f;
    frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;

    const tintide::WindowPalette darkPal{{0.10f, 0.14f, 0.22f}, {0.24f, 0.32f, 0.48f}};
    const tintide::WindowPalette lightPal{{0.96f, 0.97f, 0.99f}, {0.78f, 0.86f, 0.96f}};
    const tintide::WindowPalette warmPal{{0.98f, 0.88f, 0.72f}, {0.90f, 0.68f, 0.50f}};

    primary.SetTargetPalette(darkPal);
    for (int i = 0; i < 180; ++i) {
        primary.Step(1.0f / 60.0f, cfg, frame);
    }
    TINTIDE_EXPECT(frame.pigmentInT >= 0.999f);

    // 1. Enter dual split at splitX = 0.60: splitBoundaryX snaps immediately from idle,
    //    dualSplitWeight & dualSplitDive ramp smoothly without snapping
    secondary.SetTargetPalette(lightPal);
    frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
    secondary.StepSecondary(1.0f / 60.0f, cfg, true, 0.60f, frame);
    TINTIDE_EXPECT(std::abs(frame.splitBoundaryX - 0.60f) < 0.001f);
    TINTIDE_EXPECT(frame.dualSplitWeight > 0.01f && frame.dualSplitWeight < 0.50f);
    TINTIDE_EXPECT(frame.dualSplitDive > 0.005f && frame.dualSplitDive < 0.20f);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Active60Fps);
    AssertFrameFiniteAndBounded(frame);

    // Verify linear symmetric progress (shader applies spatial exponential curve so both directions are slowest near splitX)
    const float diveAfter1FrameEnter = frame.dualSplitDive;
    for (int i = 0; i < 60; ++i) {
        primary.Step(1.0f / 60.0f, cfg, frame);
        secondary.StepSecondary(1.0f / 60.0f, cfg, true, 0.60f, frame);
    }
    TINTIDE_EXPECT(frame.dualSplitDive > 0.25f && frame.dualSplitDive < 0.45f);

    for (int i = 0; i < 150; ++i) {
        frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
        primary.Step(1.0f / 60.0f, cfg, frame);
        secondary.StepSecondary(1.0f / 60.0f, cfg, true, 0.60f, frame);
    }
    TINTIDE_EXPECT(frame.dualSplitWeight >= 0.999f);
    TINTIDE_EXPECT(frame.dualSplitDive >= 0.999f);
    TINTIDE_EXPECT(frame.secPigmentInT >= 0.999f);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);

    // 2. Right pane switches color (light -> warm): secondary animates while primary stays 100% undisturbed
    secondary.SetTargetPalette(warmPal);
    for (int i = 0; i < 20; ++i) {
        frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
        primary.Step(1.0f / 60.0f, cfg, frame);
        secondary.StepSecondary(1.0f / 60.0f, cfg, true, 0.60f, frame);
    }
    TINTIDE_EXPECT(frame.pigmentInT >= 0.999f);
    TINTIDE_EXPECT(frame.pigmentOutT >= 0.999f);
    TINTIDE_EXPECT(frame.secPigmentInT > 0.05f && frame.secPigmentInT < 0.90f);
    TINTIDE_EXPECT(frame.secPigmentOutUseLiveMask);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Active60Fps);

    for (int i = 0; i < 180; ++i) {
        primary.Step(1.0f / 60.0f, cfg, frame);
        secondary.StepSecondary(1.0f / 60.0f, cfg, true, 0.60f, frame);
    }
    TINTIDE_EXPECT(frame.secPigmentInT >= 0.999f);

    // 3. Resizing Win11 split divider (0.60 -> 0.40) moves splitBoundaryX smoothly without snapping
    secondary.StepSecondary(1.0f / 60.0f, cfg, true, 0.40f, frame);
    TINTIDE_EXPECT(frame.splitBoundaryX < 0.60f && frame.splitBoundaryX > 0.45f);

    // 4. Exit dual split while primary remains maximized: secondary washes out cleanly while holding dualSplitWeight > 0,
    //    and dualSplitDive immediately begins gliding back toward 0 at the exact same symmetric rate as enter.
    secondary.StepSecondary(1.0f / 60.0f, cfg, false, 0.40f, frame);
    TINTIDE_EXPECT(frame.secPigmentInT == 0.0f);
    TINTIDE_EXPECT(frame.secPigmentOutPeak >= 0.99f);
    TINTIDE_EXPECT(!frame.secPigmentOutUseLiveMask);
    TINTIDE_EXPECT(frame.dualSplitWeight > 0.90f);
    TINTIDE_EXPECT(std::abs((1.0f - frame.dualSplitDive) - diveAfter1FrameEnter) < 1e-4f);

    for (int i = 0; i < 15; ++i) {
        primary.Step(1.0f / 60.0f, cfg, frame);
        secondary.StepSecondary(1.0f / 60.0f, cfg, false, 0.40f, frame);
    }
    TINTIDE_EXPECT(frame.dualSplitWeight > 0.90f);
    TINTIDE_EXPECT(frame.dualSplitDive > 0.80f && frame.dualSplitDive < 0.96f);

    for (int i = 0; i < 210; ++i) {
        frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
        primary.Step(1.0f / 60.0f, cfg, frame);
        secondary.StepSecondary(1.0f / 60.0f, cfg, false, 0.40f, frame);
    }
    TINTIDE_EXPECT(frame.secPigmentOutT >= 0.999f);
    TINTIDE_EXPECT(frame.dualSplitWeight <= 0.001f);
    TINTIDE_EXPECT(frame.dualSplitDive <= 0.001f);
    TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);
    AssertFrameFiniteAndBounded(frame);
}

void TestAdvancedSubmergedDepthAndPigmentStartTide() {
    // 1. Lower submergedFullDepth (0.50x) reaches higher tide than higher submergedFullDepth (1.50x) at identical penetration.
    tintide::sim::TideSim simShallow(7701u);
    tintide::sim::TideSim simDeep(7701u);
    tintide::AppConfig cfgShallow{};
    cfgShallow.submergedFullDepth = 0.50f;
    tintide::AppConfig cfgDeep{};
    cfgDeep.submergedFullDepth = 1.50f;

    tintide::DesktopSnapshot dipSnap{};
    tintide::DippedWindow w{};
    w.left = 0.30f;
    w.right = 0.70f;
    w.penetrationPx = 24.0f; // 0.50 * taskbarHeight
    w.taskbarHeightPx = 48.0f;
    dipSnap.dippedWindows.push_back(w);

    tintide::RenderFrame fShallow{};
    tintide::RenderFrame fDeep{};
    for (int i = 0; i < 240; ++i) {
        simShallow.Step(1.0f / 60.0f, dipSnap, cfgShallow, fShallow);
        simDeep.Step(1.0f / 60.0f, dipSnap, cfgDeep, fDeep);
    }
    TINTIDE_EXPECT(simShallow.SampleTideAt(0.50f) > 0.92f);
    TINTIDE_EXPECT(simDeep.SampleTideAt(0.50f) < 0.45f);

    // 2. Lower windowPigmentStartTide (0.20) starts window pigment inflow earlier during rise than higher threshold (0.70).
    tintide::sim::TideSim simEarly(7702u);
    tintide::sim::TideSim simLate(7702u);
    tintide::AppConfig cfgEarly{};
    cfgEarly.windowPigmentStartTide = 0.20f;
    tintide::AppConfig cfgLate{};
    cfgLate.windowPigmentStartTide = 0.70f;

    tintide::DesktopSnapshot maxSnap{};
    maxSnap.hasMaximizedWindow = true;
    tintide::RenderFrame fEarly{};
    tintide::RenderFrame fLate{};
    for (int i = 0; i < 45; ++i) {
        simEarly.Step(1.0f / 60.0f, maxSnap, cfgEarly, fEarly);
        simLate.Step(1.0f / 60.0f, maxSnap, cfgLate, fLate);
    }
    TINTIDE_EXPECT(fEarly.windowPigmentPresence > fLate.windowPigmentPresence + 0.05f);
    AssertFrameFiniteAndBounded(fEarly);
    AssertFrameFiniteAndBounded(fLate);
}

void TestRapidMidSwapMultiLayerContinuity() {
    const tintide::WindowPalette palA{{0.96f, 0.97f, 0.99f}, {0.78f, 0.86f, 0.96f}};
    const tintide::WindowPalette palB{{0.10f, 0.14f, 0.22f}, {0.24f, 0.32f, 0.48f}};
    const tintide::WindowPalette palC{{0.98f, 0.86f, 0.70f}, {0.90f, 0.66f, 0.48f}};
    const tintide::WindowPalette palD{{0.18f, 0.62f, 0.44f}, {0.34f, 0.78f, 0.60f}};

    tintide::AppConfig cfg{};
    tintide::RenderFrame frame{};
    frame.hasWindowPigmentSource = true;
    frame.windowPigmentPresence = 1.0f;

    // 1. A -> B interrupted halfway back to A (A -> B -> A): zero rewind, zero color collapse, clean settle to A.
    {
        tintide::sim::PigmentSim pigment(2026u);
        pigment.Reset("white", true);
        pigment.SetTargetPalette(palA);
        for (int i = 0; i < 200; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 1);

        pigment.SetTargetPalette(palB);
        for (int i = 0; i < 55; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 2);
        const float aOutMid = pigment.Layers()[0].outProgress;
        const float bInMid = pigment.Layers()[1].inProgress;
        const float aSeed = pigment.Layers()[0].seed;
        const float bSeed = pigment.Layers()[1].seed;
        TINTIDE_EXPECT(aOutMid > 0.20f && aOutMid < 0.85f);
        TINTIDE_EXPECT(bInMid > 0.20f && bInMid < 0.85f);

        // Immediately switch back to A mid-flight
        pigment.SetTargetPalette(palA);
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 3);
        TINTIDE_EXPECT(std::abs(pigment.Layers()[0].outProgress - aOutMid) < 1e-5f);
        TINTIDE_EXPECT(pigment.Layers()[0].seed == aSeed);
        TINTIDE_EXPECT(pigment.Layers()[1].mode == tintide::PigmentLayerMode::OutSwap);
        TINTIDE_EXPECT(pigment.Layers()[1].outProgress == 0.0f);
        TINTIDE_EXPECT(std::abs(pigment.Layers()[1].inProgress - bInMid) < 1e-5f);
        TINTIDE_EXPECT(pigment.Layers()[1].seed == bSeed);
        TINTIDE_EXPECT(std::abs(pigment.Layers()[1].winRgb.r - palB.winRgb.r) < 1e-4f);
        TINTIDE_EXPECT(pigment.Layers()[2].mode == tintide::PigmentLayerMode::ActiveSwap);
        TINTIDE_EXPECT(pigment.Layers()[2].inProgress == 0.0f);
        TINTIDE_EXPECT(std::abs(pigment.Layers()[2].winRgb.r - palA.winRgb.r) < 1e-4f);

        // Advance and verify monotonic completion to settled pure A at Calm30Fps
        for (int i = 0; i < 240; ++i) {
            frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
            pigment.Step(1.0f / 60.0f, cfg, frame);
            AssertFrameFiniteAndBounded(frame);
        }
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 1);
        TINTIDE_EXPECT(std::abs(frame.primaryLayers[0].winRgb.r - palA.winRgb.r) < 1e-4f);
        TINTIDE_EXPECT(frame.primaryLayers[0].inProgress >= 0.999f);
        TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);
    }

    // 2. Rapid 4-window spam A -> B -> C -> D within <1s: preserves all 4 layers (A, B, C, D) continuously without eviction, settles to D.
    {
        tintide::sim::PigmentSim pigment(2027u);
        pigment.Reset("white", true);
        pigment.SetTargetPalette(palA);
        for (int i = 0; i < 200; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }

        pigment.SetTargetPalette(palB);
        for (int i = 0; i < 25; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }
        pigment.SetTargetPalette(palC);
        for (int i = 0; i < 25; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 3);
        const float aOutBeforeD = pigment.Layers()[0].outProgress;
        const float bOutBeforeD = pigment.Layers()[1].outProgress;
        const float cInBeforeD = pigment.Layers()[2].inProgress;
        const float aSeed = pigment.Layers()[0].seed;
        const float bSeed = pigment.Layers()[1].seed;
        const float cSeed = pigment.Layers()[2].seed;

        pigment.SetTargetPalette(palD);
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 4);
        // Oldest A stays intact in slot 0; B stays intact in slot 1; C converts cleanly to OutSwap in slot 2; D arrives in slot 3.
        TINTIDE_EXPECT(pigment.Layers()[0].seed == aSeed);
        TINTIDE_EXPECT(std::abs(pigment.Layers()[0].outProgress - aOutBeforeD) < 1e-5f);
        TINTIDE_EXPECT(pigment.Layers()[1].seed == bSeed);
        TINTIDE_EXPECT(std::abs(pigment.Layers()[1].outProgress - bOutBeforeD) < 1e-5f);
        TINTIDE_EXPECT(pigment.Layers()[2].seed == cSeed);
        TINTIDE_EXPECT(pigment.Layers()[2].mode == tintide::PigmentLayerMode::OutSwap);
        TINTIDE_EXPECT(pigment.Layers()[2].outProgress == 0.0f);
        TINTIDE_EXPECT(std::abs(pigment.Layers()[2].inProgress - cInBeforeD) < 1e-5f);
        TINTIDE_EXPECT(pigment.Layers()[3].mode == tintide::PigmentLayerMode::ActiveSwap);
        TINTIDE_EXPECT(std::abs(pigment.Layers()[3].winRgb.g - palD.winRgb.g) < 1e-4f);

        for (int i = 0; i < 260; ++i) {
            frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
            pigment.Step(1.0f / 60.0f, cfg, frame);
            AssertFrameFiniteAndBounded(frame);
        }
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 1);
        TINTIDE_EXPECT(std::abs(frame.primaryLayers[0].winRgb.g - palD.winRgb.g) < 1e-4f);
        TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);
    }

    // 3. Mid-swap A -> B abruptly exiting to desktop: both layers transition to OutExit without rewinding A or blending colors.
    {
        tintide::sim::PigmentSim pigment(2028u);
        pigment.Reset("white", true);
        pigment.SetTargetPalette(palA);
        for (int i = 0; i < 200; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }
        pigment.SetTargetPalette(palB);
        for (int i = 0; i < 45; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }
        const float aOutBeforeExit = pigment.Layers()[0].outProgress;
        const float bInBeforeExit = pigment.Layers()[1].inProgress;

        frame.hasWindowPigmentSource = false;
        frame.windowPigmentPresence = 0.0f;
        frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
        pigment.Step(1.0f / 60.0f, cfg, frame);

        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 2);
        TINTIDE_EXPECT(frame.primaryLayers[0].mode == tintide::PigmentLayerMode::OutExit);
        TINTIDE_EXPECT(frame.primaryLayers[0].outProgress > aOutBeforeExit); // Monotonic, no rewind!
        TINTIDE_EXPECT(std::abs(frame.primaryLayers[0].winRgb.r - palA.winRgb.r) < 1e-4f);
        TINTIDE_EXPECT(frame.primaryLayers[1].mode == tintide::PigmentLayerMode::OutExit);
        TINTIDE_EXPECT(std::abs(frame.primaryLayers[1].inProgress - bInBeforeExit) < 1e-5f);
        TINTIDE_EXPECT(std::abs(frame.primaryLayers[1].winRgb.r - palB.winRgb.r) < 1e-4f);
        TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Active60Fps);

        for (int i = 0; i < 120; ++i) {
            frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
            pigment.Step(1.0f / 60.0f, cfg, frame);
            AssertFrameFiniteAndBounded(frame);
        }
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 0);
        TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);
    }
}

void TestUnboundedRapidColorSwapZeroPop() {
    auto makeDistinctPalette = [](int idx) -> tintide::WindowPalette {
        const float r = 0.12f + 0.031f * static_cast<float>((idx * 7) % 25);
        const float g = 0.14f + 0.032f * static_cast<float>((idx * 11 + 5) % 25);
        const float b = 0.16f + 0.030f * static_cast<float>((idx * 17 + 9) % 25);
        return tintide::WindowPalette{
            tintide::RgbColor{r, g, b},
            tintide::RgbColor{r * 0.82f + 0.08f, g * 0.82f + 0.08f, b * 0.82f + 0.08f}
        };
    };

    auto assertNoForceEviction = [](const std::array<tintide::PigmentLayerState, tintide::kMaxPigmentLayers>& prevLayers,
                                    std::size_t prevCount,
                                    const std::array<tintide::PigmentLayerState, tintide::kMaxPigmentLayers>& currLayers,
                                    std::size_t currCount) {
        for (std::size_t i = 0; i < prevCount; ++i) {
            const auto& oldL = prevLayers[i];
            // Invisible just-spawned layers (inProgress <= 0.005) may be retargeted in-place with zero pop.
            if (oldL.inProgress <= 0.005f) {
                continue;
            }
            bool stillPresent = false;
            for (std::size_t j = 0; j < currCount; ++j) {
                if (std::abs(currLayers[j].seed - oldL.seed) < 1e-6f &&
                    std::abs(currLayers[j].winRgb.r - oldL.winRgb.r) < 1e-5f &&
                    std::abs(currLayers[j].winRgb.g - oldL.winRgb.g) < 1e-5f) {
                    stillPresent = true;
                    break;
                }
            }
            if (!stillPresent) {
                // Any visible layer that leaves the active array must have been outgoing and naturally reached completion.
                const bool wasOutgoing =
                    (oldL.mode == tintide::PigmentLayerMode::OutSwap ||
                     oldL.mode == tintide::PigmentLayerMode::OutExit);
                TINTIDE_EXPECT(wasOutgoing);
                TINTIDE_EXPECT(oldL.outProgress >= 0.85f);
            }
        }
    };

    tintide::AppConfig cfg{};
    tintide::RenderFrame frame{};
    frame.hasWindowPigmentSource = true;
    frame.windowPigmentPresence = 1.0f;

    // 1. 25 consecutive rapid swaps (every 4 frames = ~66ms): zero forced eviction, pending coalescing, exact final convergence.
    {
        tintide::sim::PigmentSim pigment(3001u);
        pigment.Reset("white", true);
        const auto pal0 = makeDistinctPalette(0);
        pigment.SetTargetPalette(pal0);
        for (int i = 0; i < 200; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 1);

        auto prevLayers = pigment.Layers();
        std::size_t prevCount = pigment.ActiveLayerCount();
        bool sawPending = false;
        std::size_t peakLayers = 0;
        tintide::WindowPalette finalPal = pal0;

        for (int swapIdx = 1; swapIdx <= 25; ++swapIdx) {
            finalPal = makeDistinctPalette(swapIdx);
            pigment.SetTargetPalette(finalPal);
            if (pigment.HasPendingPalette()) {
                sawPending = true;
            }
            // Verify SetTargetPalette itself never force-evicts any layer.
            assertNoForceEviction(prevLayers, prevCount, pigment.Layers(), pigment.ActiveLayerCount());
            prevLayers = pigment.Layers();
            prevCount = pigment.ActiveLayerCount();
            peakLayers = std::max(peakLayers, prevCount);

            for (int f = 0; f < 4; ++f) {
                frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
                pigment.Step(1.0f / 60.0f, cfg, frame);
                AssertFrameFiniteAndBounded(frame);
                assertNoForceEviction(prevLayers, prevCount, pigment.Layers(), pigment.ActiveLayerCount());
                prevLayers = pigment.Layers();
                prevCount = pigment.ActiveLayerCount();
                peakLayers = std::max(peakLayers, prevCount);
            }
        }

        TINTIDE_EXPECT(peakLayers == tintide::kMaxPigmentLayers);
        TINTIDE_EXPECT(sawPending);

        // Let all trailing layers and pending target drain and settle cleanly.
        for (int f = 0; f < 360; ++f) {
            frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
            pigment.Step(1.0f / 60.0f, cfg, frame);
            AssertFrameFiniteAndBounded(frame);
            assertNoForceEviction(prevLayers, prevCount, pigment.Layers(), pigment.ActiveLayerCount());
            prevLayers = pigment.Layers();
            prevCount = pigment.ActiveLayerCount();
        }

        TINTIDE_EXPECT(!pigment.HasPendingPalette());
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 1);
        TINTIDE_EXPECT(std::abs(frame.primaryLayers[0].winRgb.r - finalPal.winRgb.r) < 1e-4f);
        TINTIDE_EXPECT(std::abs(frame.primaryLayers[0].winRgb.g - finalPal.winRgb.g) < 1e-4f);
        TINTIDE_EXPECT(std::abs(frame.primaryLayers[0].winRgb.b - finalPal.winRgb.b) < 1e-4f);
        TINTIDE_EXPECT(frame.primaryLayers[0].inProgress >= 0.999f);
        TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);
    }

    // 2. Full-queue pending state interrupted by abrupt exit to desktop: clears pending, exits smoothly with zero ghost layers.
    {
        tintide::sim::PigmentSim pigment(3002u);
        pigment.Reset("white", true);
        frame.hasWindowPigmentSource = true;
        frame.windowPigmentPresence = 1.0f;
        for (int i = 0; i < 180; ++i) {
            pigment.Step(1.0f / 60.0f, cfg, frame);
        }

        for (int swapIdx = 1; swapIdx <= 12; ++swapIdx) {
            pigment.SetTargetPalette(makeDistinctPalette(swapIdx + 30));
            for (int f = 0; f < 4; ++f) {
                pigment.Step(1.0f / 60.0f, cfg, frame);
            }
        }
        // Trigger one more swap while all 8 slots are occupied so pendingPalette_ is actively queued right before exit.
        pigment.SetTargetPalette(makeDistinctPalette(99));
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == tintide::kMaxPigmentLayers);
        TINTIDE_EXPECT(pigment.HasPendingPalette());

        frame.hasWindowPigmentSource = false;
        frame.windowPigmentPresence = 0.0f;
        pigment.Step(1.0f / 60.0f, cfg, frame);
        TINTIDE_EXPECT(!pigment.HasPendingPalette());
        for (std::size_t i = 0; i < pigment.ActiveLayerCount(); ++i) {
            TINTIDE_EXPECT(pigment.Layers()[i].mode == tintide::PigmentLayerMode::OutExit);
        }

        for (int f = 0; f < 160; ++f) {
            frame.targetFpsTier = tintide::FrameRateTier::Calm30Fps;
            pigment.Step(1.0f / 60.0f, cfg, frame);
            AssertFrameFiniteAndBounded(frame);
        }
        TINTIDE_EXPECT(pigment.ActiveLayerCount() == 0);
        TINTIDE_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Calm30Fps);
    }
}

void TestBottomEdgeTriggeredDipDepthAndPigmentInflow() {
    tintide::sim::TideSim tide(1701u);
    tintide::AppConfig cfg{};
    cfg.submergedFullDepth = 1.0f;

    // 1. Halfway past taskbar bottom (penetrationPx = 23 / 46): partial rise AND pigment already begins flowing
    //    because the window physically crossed taskbar bottom (winBottomY == 0.0).
    tintide::DesktopSnapshot snap{};
    tintide::DippedWindow win{};
    win.left = 0.30f;
    win.right = 0.70f;
    win.penetrationPx = 23.0f;
    win.taskbarHeightPx = 46.0f;
    win.triggerAtTaskbarBottom = true;
    snap.dippedWindows.push_back(win);

    tintide::RenderFrame frame{};
    for (int i = 0; i < 240; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    const float halfTide = tide.SampleTideAt(0.50f);
    const float halfPigment = tide.SampleWindowPigmentAt(0.50f);
    TINTIDE_EXPECT(halfTide > 0.35f && halfTide < 0.65f);
    TINTIDE_EXPECT(halfPigment > 0.08f);

    // 2. Full depth past taskbar bottom (penetrationPx = 46 / 46): full height and full pigment
    snap.dippedWindows[0].penetrationPx = 46.0f;
    for (int i = 0; i < 240; ++i) {
        tide.Step(1.0f / 60.0f, snap, cfg, frame);
    }
    const float fullTide = tide.SampleTideAt(0.50f);
    const float fullPigment = tide.SampleWindowPigmentAt(0.50f);
    TINTIDE_EXPECT(fullTide > 0.94f);
    TINTIDE_EXPECT(fullPigment > 0.90f);
    AssertFrameFiniteAndBounded(frame);
}

void TestRiverConstantsEquivalence() {
    using namespace tintide::render;
    using tintide::render::detail::Lerp;
    using tintide::render::detail::SafeSmoothstep;

    struct RefEval {
        float wLow = 0.0f;
        float wMid = 0.0f;
        float wMain = 0.0f;
        float wSeam = 0.0f;
        float driftX = 0.0f;
        float endLowX = 1.38f;
        float endMidX = 1.38f;
        float endMainX = 1.38f;
        float follow = 0.0f;
    };

    auto evalReference = [](const tintide::PigmentLayerState& L,
                            float x,
                            float localWinIn,
                            float tideOutMask,
                            float activeFollow,
                            float riseStartX,
                            float swapStartX,
                            float seamStartX,
                            float seamFeather,
                            float weightMul,
                            bool alwaysIncludeLiveMaskInOut) {
        RefEval ev{};
        ev.follow = activeFollow;
        if (L.mode == tintide::PigmentLayerMode::Inactive || weightMul <= 0.002f) {
            return ev;
        }
        if (L.mode == tintide::PigmentLayerMode::ActiveRise) {
            const float localIn = std::min(L.inProgress, localWinIn);
            ev.wLow = SafeSmoothstep(0.00f, 0.50f, localIn) * weightMul;
            ev.wMid = SafeSmoothstep(0.22f, 0.76f, localIn) * weightMul;
            ev.wMain = SafeSmoothstep(0.44f, 0.94f, localIn) * weightMul;
            ev.wSeam = SafeSmoothstep(0.68f, 1.00f, localIn) * weightMul;
            ev.endLowX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.00f, 0.50f, L.inProgress));
            ev.endMidX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.22f, 0.76f, L.inProgress));
            ev.endMainX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.44f, 0.94f, L.inProgress));
        } else if (L.mode == tintide::PigmentLayerMode::ActiveSwap) {
            const float inLowF = SafeSmoothstep(0.00f, 0.56f, L.inProgress);
            const float inMidF = SafeSmoothstep(0.06f, 0.64f, L.inProgress);
            const float inMainF = SafeSmoothstep(0.10f, 0.70f, L.inProgress);
            ev.wLow = SafeSmoothstep(0.00f, 0.50f, localWinIn) * inLowF * weightMul;
            ev.wMid = SafeSmoothstep(0.22f, 0.76f, localWinIn) * inMidF * weightMul;
            ev.wMain = SafeSmoothstep(0.44f, 0.94f, localWinIn) * inMainF * weightMul;
            const float seamFront = Lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, L.inProgress));
            const float seamInCov = 1.0f - SafeSmoothstep(seamFront - seamFeather, seamFront + seamFeather, x);
            ev.wSeam = SafeSmoothstep(0.68f, 1.00f, localWinIn) * seamInCov * weightMul;
            ev.endLowX = Lerp(swapStartX, 1.38f, inLowF);
            ev.endMidX = Lerp(swapStartX, 1.38f, inMidF);
            ev.endMainX = Lerp(swapStartX, 1.38f, inMainF);
        } else if (L.mode == tintide::PigmentLayerMode::OutSwap) {
            const float outMask = std::max(localWinIn, tideOutMask);
            const float outDrift = SafeSmoothstep(0.18f, 1.00f, L.outProgress) * 0.52f;
            const float outLowF = 1.0f - SafeSmoothstep(0.28f, 0.90f, L.outProgress);
            const float outMidF = 1.0f - SafeSmoothstep(0.34f, 0.95f, L.outProgress);
            const float outMainF = 1.0f - SafeSmoothstep(0.38f, 1.00f, L.outProgress);
            const float outBack = Lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, L.outProgress));
            const float seamOutRem = SafeSmoothstep(outBack - seamFeather, outBack + seamFeather, x);
            if (L.enteredViaSwap) {
                const float peakLowF = SafeSmoothstep(0.00f, 0.56f, L.inProgress);
                const float peakMidF = SafeSmoothstep(0.06f, 0.64f, L.inProgress);
                const float peakMainF = SafeSmoothstep(0.10f, 0.70f, L.inProgress);
                ev.wLow = SafeSmoothstep(0.00f, 0.50f, outMask) * peakLowF * outLowF * weightMul;
                ev.wMid = SafeSmoothstep(0.22f, 0.76f, outMask) * peakMidF * outMidF * weightMul;
                ev.wMain = SafeSmoothstep(0.44f, 0.94f, outMask) * peakMainF * outMainF * weightMul;
                const float reachedFront = Lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, L.inProgress)) + outDrift * 1.15f;
                const float seamInCov = 1.0f - SafeSmoothstep(reachedFront - seamFeather, reachedFront + seamFeather, x);
                ev.wSeam = SafeSmoothstep(0.68f, 1.00f, outMask) * seamInCov * seamOutRem * weightMul;
                ev.endLowX = Lerp(swapStartX, 1.38f, peakLowF) + outDrift * 0.18f;
                ev.endMidX = Lerp(swapStartX, 1.38f, peakMidF) + outDrift * 0.18f;
                ev.endMainX = Lerp(swapStartX, 1.38f, peakMainF) + outDrift * 0.18f;
            } else {
                const float outBaseIn = std::min(L.inProgress, outMask);
                ev.wLow = SafeSmoothstep(0.00f, 0.50f, outBaseIn) * outLowF * weightMul;
                ev.wMid = SafeSmoothstep(0.22f, 0.76f, outBaseIn) * outMidF * weightMul;
                ev.wMain = SafeSmoothstep(0.44f, 0.94f, outBaseIn) * outMainF * weightMul;
                ev.wSeam = SafeSmoothstep(0.68f, 1.00f, outBaseIn) * seamOutRem * weightMul;
                ev.endLowX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.00f, 0.50f, L.inProgress)) + outDrift * 0.18f;
                ev.endMidX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.22f, 0.76f, L.inProgress)) + outDrift * 0.18f;
                ev.endMainX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.44f, 0.94f, L.inProgress)) + outDrift * 0.18f;
            }
            ev.driftX = outDrift;
        } else {
            const float outMask = alwaysIncludeLiveMaskInOut ? std::max(localWinIn, tideOutMask) : tideOutMask;
            const float outDrift = L.outProgress * 0.54f;
            const float fadeLow = 1.0f - SafeSmoothstep(0.24f, 0.96f, L.outProgress);
            const float fadeMid = 1.0f - SafeSmoothstep(0.12f, 0.78f, L.outProgress);
            const float fadeMain = 1.0f - SafeSmoothstep(0.00f, 0.58f, L.outProgress);
            const float fadeSeam = 1.0f - SafeSmoothstep(0.00f, 0.22f, L.outProgress);
            if (L.enteredViaSwap) {
                const float peakLowF = SafeSmoothstep(0.00f, 0.56f, L.inProgress);
                const float peakMidF = SafeSmoothstep(0.06f, 0.64f, L.inProgress);
                const float peakMainF = SafeSmoothstep(0.10f, 0.70f, L.inProgress);
                ev.wLow = SafeSmoothstep(0.00f, 0.50f, outMask) * peakLowF * fadeLow * weightMul;
                ev.wMid = SafeSmoothstep(0.22f, 0.76f, outMask) * peakMidF * fadeMid * weightMul;
                ev.wMain = SafeSmoothstep(0.44f, 0.94f, outMask) * peakMainF * fadeMain * weightMul;
                const float reachedFront = Lerp(seamStartX, 1.22f, SafeSmoothstep(0.08f, 0.92f, L.inProgress)) + outDrift * 0.50f;
                const float seamInCov = 1.0f - SafeSmoothstep(reachedFront - seamFeather, reachedFront + seamFeather, x);
                ev.wSeam = SafeSmoothstep(0.68f, 1.00f, outMask) * seamInCov * fadeSeam * weightMul;
                ev.endLowX = Lerp(swapStartX, 1.38f, peakLowF) + outDrift * 0.18f;
                ev.endMidX = Lerp(swapStartX, 1.38f, peakMidF) + outDrift * 0.18f;
                ev.endMainX = Lerp(swapStartX, 1.38f, peakMainF) + outDrift * 0.18f;
            } else {
                const float outBaseIn = std::min(L.inProgress, outMask);
                ev.wLow = SafeSmoothstep(0.00f, 0.50f, outBaseIn) * fadeLow * weightMul;
                ev.wMid = SafeSmoothstep(0.22f, 0.76f, outBaseIn) * fadeMid * weightMul;
                ev.wMain = SafeSmoothstep(0.44f, 0.94f, outBaseIn) * fadeMain * weightMul;
                ev.wSeam = SafeSmoothstep(0.68f, 1.00f, outBaseIn) * fadeSeam * weightMul;
                ev.endLowX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.00f, 0.50f, L.inProgress)) + outDrift * 0.18f;
                ev.endMidX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.22f, 0.76f, L.inProgress)) + outDrift * 0.18f;
                ev.endMainX = Lerp(riseStartX, 1.38f, SafeSmoothstep(0.44f, 0.94f, L.inProgress)) + outDrift * 0.18f;
            }
            ev.driftX = outDrift;
            ev.follow = Lerp(activeFollow, 0.14f, SafeSmoothstep(0.0f, 0.25f, L.outProgress));
        }
        return ev;
    };

    auto evalPreparedOnGpu = [](const PreparedPigmentLayerCB& P, float x, float localWinIn, float tideOutMask) {
        RefEval ev{};
        const float rawMask = (P.maskMode < 0.5f)
            ? localWinIn
            : ((P.maskMode < 1.5f) ? std::max(localWinIn, tideOutMask) : tideOutMask);
        const float m = std::min(rawMask, P.inProgressCap);
        const float seamInCov = 1.0f - SafeSmoothstep(P.seamInEdge0, P.seamInEdge1, x);
        const float seamOutRem = SafeSmoothstep(P.seamOutEdge0, P.seamOutEdge1, x);
        ev.wLow = SafeSmoothstep(0.00f, 0.50f, m) * P.scaleLow;
        ev.wMid = SafeSmoothstep(0.22f, 0.76f, m) * P.scaleMid;
        ev.wMain = SafeSmoothstep(0.44f, 0.94f, m) * P.scaleMain;
        ev.wSeam = SafeSmoothstep(0.68f, 1.00f, m) * P.scaleSeam * seamInCov * seamOutRem;
        ev.driftX = P.driftX;
        ev.endLowX = P.endLowX;
        ev.endMidX = P.endMidX;
        ev.endMainX = P.endMainX;
        ev.follow = P.follow;
        return ev;
    };

    const std::array<tintide::PigmentLayerMode, 4> modes = {
        tintide::PigmentLayerMode::ActiveRise,
        tintide::PigmentLayerMode::ActiveSwap,
        tintide::PigmentLayerMode::OutSwap,
        tintide::PigmentLayerMode::OutExit
    };
    const std::array<float, 4> progressSamples = {0.0f, 0.27f, 0.63f, 1.0f};
    const std::array<float, 4> xSamples = {0.0f, 0.31f, 0.68f, 1.0f};
    const std::array<float, 3> maskSamples = {0.0f, 0.55f, 1.0f};

    for (bool isSecondary : {false, true}) {
        const float splitX = 0.52f;
        const float riseStartX = isSecondary ? std::min(0.95f, splitX + 0.28f) : 0.55f;
        const float swapStartX = isSecondary ? std::min(0.92f, splitX + 0.22f) : 0.32f;
        const float seamStartX = isSecondary ? (splitX - 0.18f) : -0.22f;
        const float seamFeather = isSecondary ? 0.18f : 0.22f;
        const float weightMul = isSecondary ? 0.76f : 1.0f;
        const float activeFollow = 0.72f;

        for (auto mode : modes) {
            for (bool enteredViaSwap : {false, true}) {
                for (float inP : progressSamples) {
                    for (float outP : progressSamples) {
                        tintide::PigmentLayerState layer{};
                        layer.winRgb = {0.82f, 0.44f, 0.28f};
                        layer.midRgb = {0.26f, 0.51f, 0.74f};
                        layer.inProgress = inP;
                        layer.outProgress = outP;
                        layer.seed = 2.3f;
                        layer.mode = mode;
                        layer.enteredViaSwap = enteredViaSwap;

                        PreparedPigmentLayerCB prepared{};
                        const bool ok = tintide::render::detail::PreparePigmentLayer(
                            layer,
                            activeFollow,
                            riseStartX,
                            swapStartX,
                            seamStartX,
                            seamFeather,
                            weightMul,
                            isSecondary,
                            false,
                            prepared
                        );
                        TINTIDE_EXPECT(ok);

                        for (float x : xSamples) {
                            for (float localWinIn : maskSamples) {
                                for (float tideOutMask : maskSamples) {
                                    const RefEval ref = evalReference(
                                        layer, x, localWinIn, tideOutMask, activeFollow,
                                        riseStartX, swapStartX, seamStartX, seamFeather,
                                        weightMul, isSecondary
                                    );
                                    const RefEval opt = evalPreparedOnGpu(prepared, x, localWinIn, tideOutMask);
                                    TINTIDE_EXPECT(std::abs(ref.wLow - opt.wLow) < 1e-5f);
                                    TINTIDE_EXPECT(std::abs(ref.wMid - opt.wMid) < 1e-5f);
                                    TINTIDE_EXPECT(std::abs(ref.wMain - opt.wMain) < 1e-5f);
                                    TINTIDE_EXPECT(std::abs(ref.wSeam - opt.wSeam) < 1e-5f);
                                    TINTIDE_EXPECT(std::abs(ref.driftX - opt.driftX) < 1e-5f);
                                    TINTIDE_EXPECT(std::abs(ref.endLowX - opt.endLowX) < 1e-5f);
                                    TINTIDE_EXPECT(std::abs(ref.endMidX - opt.endMidX) < 1e-5f);
                                    TINTIDE_EXPECT(std::abs(ref.endMainX - opt.endMainX) < 1e-5f);
                                    TINTIDE_EXPECT(std::abs(ref.follow - opt.follow) < 1e-5f);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Verify sparse active-layer compaction preserves oldest->newest order and skips secondary when inactive
    tintide::RenderFrame frame{};
    tintide::AppConfig cfg{};
    frame.dualSplitWeight = 0.0f;
    frame.primaryLayers[1].mode = tintide::PigmentLayerMode::OutSwap;
    frame.primaryLayers[1].seed = 1.1f;
    frame.primaryLayers[1].inProgress = 0.8f;
    frame.primaryLayers[1].outProgress = 0.2f;
    frame.primaryLayers[4].mode = tintide::PigmentLayerMode::ActiveSwap;
    frame.primaryLayers[4].seed = 4.4f;
    frame.primaryLayers[4].inProgress = 0.6f;
    frame.secondaryLayers[0].mode = tintide::PigmentLayerMode::ActiveRise;
    frame.secondaryLayers[0].inProgress = 0.9f;

    const RiverConstants cbSingle = BuildRiverConstants(frame, cfg, 1920.0f, 48.0f);
    TINTIDE_EXPECT(cbSingle.primaryLayerCount == 2u);
    TINTIDE_EXPECT(std::abs(cbSingle.primaryLayers[0].seed - 1.1f) < 1e-5f);
    TINTIDE_EXPECT(std::abs(cbSingle.primaryLayers[1].seed - 4.4f) < 1e-5f);
    TINTIDE_EXPECT(cbSingle.secondaryLayerCount == 0u);

    frame.dualSplitWeight = 0.85f;
    const RiverConstants cbSplit = BuildRiverConstants(frame, cfg, 1920.0f, 48.0f);
    TINTIDE_EXPECT(cbSplit.secondaryLayerCount == 1u);
}

} // namespace

int main() {
    TestFullscreenRiseAndNonRewindingInterrupt();
    TestShorelineToggleAndAdaptiveFrameTiers();
    TestLocalizedWindowDipDepthMapping();
    TestShallowNotSubmergedDoesNotTriggerBowWave();
    TestSubmergedBowWavePilingAndLiftCancellation();
    TestMultiWindowDippedMerge();
    TestSubstepConsistencyAndExtremeStability();
    TestPigmentStreamSheddingStateMachine();
    TestScreenEdgeFlushSnappedWindows();
    TestFullscreenPureWallpaperRiseAndStaggeredPigmentInflow();
    TestFullscreenExitFastOutflowAndLazinessScaling();
    TestMidInflowExitContinuity();
    TestFloatingWindowSymmetricSlopeAndWidthScaling();
    TestSnappedHalfScreenExitSpatialIsolation();
    TestLeftEdgeRisesWithoutBoundaryStall();
    TestUserPauseGracefulDrainAndResume();
    TestWallpaperPaletteLowPassSmoothingAndTauClamping();
    TestDualSplitSecondaryPigmentSlotIndependenceAndTransitions();
    TestAdvancedSubmergedDepthAndPigmentStartTide();
    TestRapidMidSwapMultiLayerContinuity();
    TestUnboundedRapidColorSwapZeroPop();
    TestBottomEdgeTriggeredDipDepthAndPigmentInflow();
    TestRiverConstantsEquivalence();

    if (gFailures == 0) {
        std::cout << "[PASS] All tintide_sim unit tests passed (23 suites).\n";
        return 0;
    }
    std::cerr << "[FAIL] " << gFailures << " assertion(s) failed.\n";
    return 1;
}
