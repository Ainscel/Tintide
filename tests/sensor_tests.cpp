#include "sensors/window_classifier.hpp"
#include "sim/tide_sim.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void Expect(bool condition, const char* expr, int line) {
    if (!condition) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++gFailures;
    }
}

#define SENSOR_EXPECT(cond) Expect((cond), #cond, __LINE__)

// Baseline 1920x1080 @ 125% DPI (taskbar = 60 physical px = 48 logical px)
tintide::sensors::TaskbarGeometry Make125DpiGeometry() {
    tintide::sensors::TaskbarGeometry g{};
    g.monitorRect = {0, 0, 1920, 1080};
    g.workAreaRect = {0, 0, 1920, 1020};
    g.taskbarRect = {0, 1020, 1920, 1080};
    g.dpiScale = 1.25f;
    return g;
}

void TestMaximizedAndShowDesktopZOrderStop() {
    const auto geom = Make125DpiGeometry();
    tintide::sensors::WindowVelocityTracker vel;

    // 1. Maximized window above desktop shell -> hasMaximizedWindow = true
    {
        std::vector<tintide::sensors::ObservedWindow> windows;
        windows.push_back(tintide::sensors::ObservedWindow{
            1001, {0, 0, 1920, 1020}, true, true, false, false
        });
        windows.push_back(tintide::sensors::ObservedWindow{
            9000, {0, 0, 1920, 1080}, false, false, false, true // Desktop shell
        });

        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 1.0, false);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(res.primaryMaximizedWindowId == 1001);
        SENSOR_EXPECT(!res.isSuppressed);
        SENSOR_EXPECT(res.dippedWindows.empty());
    }

    // 2. Win+D (Show Desktop): desktop shell raised ABOVE the maximized window -> pure desktop!
    {
        std::vector<tintide::sensors::ObservedWindow> windows;
        windows.push_back(tintide::sensors::ObservedWindow{
            9000, {0, 0, 1920, 1080}, false, false, false, true // Desktop shell on top
        });
        windows.push_back(tintide::sensors::ObservedWindow{
            1001, {0, 0, 1920, 1020}, true, false, false, false // Maximized window hidden behind desktop
        });

        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 2.0, false);
        SENSOR_EXPECT(!res.hasMaximizedWindow);
        SENSOR_EXPECT(!res.isSuppressed);
        SENSOR_EXPECT(res.dippedWindows.empty());
    }
}

void TestSnapFitLocalizedAndDualSnapMerge() {
    const auto geom = Make125DpiGeometry();
    tintide::sensors::WindowVelocityTracker vel;

    // 1. Left-half snapped window (Win+Left) -> localized full tide [0.0, 0.5]
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {2001, {0, 0, 960, 1020}, false, true, false, false},
            {9000, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 1.0, false);
        SENSOR_EXPECT(!res.hasMaximizedWindow);
        SENSOR_EXPECT(res.snappedSpanCount == 1);
        SENSOR_EXPECT(res.dippedWindows.size() == 1);
        SENSOR_EXPECT(res.dippedWindows[0].left == 0.0f);
        SENSOR_EXPECT(std::abs(res.dippedWindows[0].right - 0.5f) < 0.005f);
        SENSOR_EXPECT(std::abs(res.dippedWindows[0].penetrationPx - 48.0f) < 0.1f);
        SENSOR_EXPECT(res.dippedWindows[0].vxNormalized == 0.0f);
        SENSOR_EXPECT(res.dippedWindows[0].isSnapped);
    }

    // 2. Bottom-right quadrant snap -> localized full tide [0.5, 1.0]
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {2002, {960, 510, 1920, 1020}, false, true, false, false},
            {9000, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 2.0, false);
        SENSOR_EXPECT(!res.hasMaximizedWindow);
        SENSOR_EXPECT(res.snappedSpanCount == 1);
        SENSOR_EXPECT(res.dippedWindows.size() == 1);
        SENSOR_EXPECT(std::abs(res.dippedWindows[0].left - 0.5f) < 0.005f);
        SENSOR_EXPECT(res.dippedWindows[0].right == 1.0f);
    }

    // 3. Left-half + Right-half dual snap with a small Win11 Snap Layout divider gap (12px)
    //    must merge seamlessly into hasMaximizedWindow = true!
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {2001, {0, 0, 954, 1020}, false, true, false, false},
            {2002, {966, 0, 1920, 1020}, false, false, false, false},
            {9000, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 3.0, false);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(res.dippedWindows.empty());
    }
}

void TestDraggingFloatingWindowDoesNotPrematurelySnap() {
    const auto geom = Make125DpiGeometry();
    tintide::sensors::WindowVelocityTracker vel;

    // A floating window actively being dragged whose bottom momentarily equals taskbarTop
    // MUST NOT trigger a snap-fit jump!
    std::vector<tintide::sensors::ObservedWindow> windows = {
        {3001, {0, 0, 960, 1020}, false, true, true /* isBeingMovedOrSized */, false},
        {9000, {0, 0, 1920, 1080}, false, false, false, true}
    };
    const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 1.0, false);
    SENSOR_EXPECT(!res.hasMaximizedWindow);
    SENSOR_EXPECT(res.snappedSpanCount == 0);
    SENSOR_EXPECT(res.dippedWindows.empty());
}

void TestDpiPenetrationConversionAndMultiWindowCap() {
    const auto geom = Make125DpiGeometry(); // 125% DPI, taskbarTop = 1020, height = 60px (48 logical px)
    tintide::sensors::WindowVelocityTracker vel;

    // Window dipped 30 physical px below 1020 -> 24.0 logical px
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {4001, {384, 500, 1152, 1050}, false, true, true, false}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 1.0, false);
        SENSOR_EXPECT(!res.hasMaximizedWindow);
        SENSOR_EXPECT(res.dippedWindows.size() == 1);
        SENSOR_EXPECT(std::abs(res.dippedWindows[0].left - 0.20f) < 0.002f);
        SENSOR_EXPECT(std::abs(res.dippedWindows[0].right - 0.60f) < 0.002f);
        SENSOR_EXPECT(std::abs(res.dippedWindows[0].penetrationPx - 24.0f) < 0.1f);
        SENSOR_EXPECT(std::abs(res.dippedWindows[0].taskbarHeightPx - 48.0f) < 0.1f);
        SENSOR_EXPECT(!res.dippedWindows[0].isSnapped);
    }

    // 20 concurrent dipped windows must be capped to 16 (matching TideSim::kMaxPreparedDips)
    {
        std::vector<tintide::sensors::ObservedWindow> many;
        for (std::uint64_t i = 0; i < 20; ++i) {
            const std::int32_t left = static_cast<std::int32_t>(i * 80);
            many.push_back({5000 + i, {left, 600, left + 200, 1050}, false, false, false, false});
        }
        const auto res = tintide::sensors::EvaluateDesktopWindows(many, geom, vel, 2.0, false);
        SENSOR_EXPECT(res.dippedWindows.size() == 16);
    }
}

void TestVelocitySmoothingTeleportClampAndIdleDecay() {
    const auto geom = Make125DpiGeometry();
    tintide::sensors::WindowVelocityTracker vel;

    // Drag rightward across taskbar at ~0.5 taskbar-widths/sec while lifting slightly upward
    double t = 1.0;
    std::int32_t x = 300;
    std::int32_t bottom = 1060;
    tintide::sensors::DesktopClassification res{};

    for (int step = 0; step < 6; ++step) {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {6001, {x, 500, x + 500, bottom}, false, true, true, false}
        };
        res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, t, false);
        t += 0.016;
        x += 16;      // ~1000 px/s -> ~0.52 taskbar-widths/sec
        bottom -= 2;  // upward -> negative vy
    }

    SENSOR_EXPECT(res.dippedWindows.size() == 1);
    SENSOR_EXPECT(res.hasActiveVelocity);
    SENSOR_EXPECT(res.dippedWindows[0].vxNormalized > 0.30f);
    SENSOR_EXPECT(res.dippedWindows[0].vyPixels < -30.0f);

    // Now hold the window stationary: velocity must decay smoothly to 0 within ~200ms
    const std::int32_t frozenX = x;
    const std::int32_t frozenBottom = bottom;
    for (int step = 0; step < 8; ++step) {
        t += 0.033;
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {6001, {frozenX, 500, frozenX + 500, frozenBottom}, false, true, true, false}
        };
        res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, t, false);
    }

    SENSOR_EXPECT(res.dippedWindows.size() == 1);
    SENSOR_EXPECT(!res.hasActiveVelocity);
    SENSOR_EXPECT(res.dippedWindows[0].vxNormalized == 0.0f);
    SENSOR_EXPECT(res.dippedWindows[0].vyPixels == 0.0f);

    // Teleport (>0.45 width in one frame) must reset velocity rather than spike
    t += 0.016;
    std::vector<tintide::sensors::ObservedWindow> teleported = {
        {6001, {1400, 500, 1900, frozenBottom}, false, true, true, false}
    };
    res = tintide::sensors::EvaluateDesktopWindows(teleported, geom, vel, t, false);
    SENSOR_EXPECT(res.dippedWindows.size() == 1);
    SENSOR_EXPECT(res.dippedWindows[0].vxNormalized == 0.0f);
}

void TestFullscreenSuppressionAndEndToEndSimIntegration() {
    const auto geom = Make125DpiGeometry();
    tintide::sensors::WindowVelocityTracker vel;

    // 1. Borderless fullscreen covering entire monitor (including taskbar)
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {7001, {0, 0, 1920, 1080}, false, true, false, false}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 1.0, false);
        SENSOR_EXPECT(res.isSuppressed);
        SENSOR_EXPECT(res.fullscreenCoverWindowId == 7001);
    }

    // 2. External SHQueryUserNotificationState fullscreen flag
    {
        std::vector<tintide::sensors::ObservedWindow> windows;
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 2.0, true);
        SENSOR_EXPECT(res.isSuppressed);
    }

    // 3. End-to-end check: suppressed classification drives TideSim into Sleep0Fps
    {
        tintide::sim::TideSim sim(888u);
        tintide::AppConfig cfg{};
        tintide::DesktopSnapshot snap{};
        snap.isSuppressed = true;
        tintide::RenderFrame frame{};
        sim.Step(1.0f / 60.0f, snap, cfg, frame);
        SENSOR_EXPECT(frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps);
    }
}

void TestPostMaximizeTransientGlitchAbsorption() {
    tintide::sensors::ClassificationStabilizer stab;

    tintide::sensors::DesktopClassification desktop{};
    tintide::sensors::DesktopClassification maximized{};
    maximized.hasMaximizedWindow = true;
    maximized.primaryMaximizedWindowId = 4242;

    // 1. Initial Desktop -> Maximized at t = 1.000s publishes immediately
    auto s0 = stab.Update(desktop, 0.500, false);
    SENSOR_EXPECT(s0.shouldPublish);
    SENSOR_EXPECT(!s0.published.hasMaximizedWindow);

    auto s1 = stab.Update(maximized, 1.000, false);
    SENSOR_EXPECT(s1.shouldPublish);
    SENSOR_EXPECT(s1.published.hasMaximizedWindow);
    SENSOR_EXPECT(!s1.needsConfirmTimer);

    // 2. Transient false Desktop reading 90ms after entering Maximized (exact Win11 DWM glitch window)
    //    must be held for confirmation instead of immediately dropping to Desktop.
    auto s2 = stab.Update(desktop, 1.090, false);
    SENSOR_EXPECT(!s2.shouldPublish);
    SENSOR_EXPECT(s2.needsConfirmTimer);
    SENSOR_EXPECT(s2.pendingDropStarted);
    SENSOR_EXPECT(s2.confirmDelayMs >= 30u);
    SENSOR_EXPECT(stab.HasPendingDrop());

    // 3. Recovery 20ms later (t = 1.110s) absorbs the glitch without ever publishing Desktop!
    auto s3 = stab.Update(maximized, 1.110, false);
    SENSOR_EXPECT(s3.shouldPublish);
    SENSOR_EXPECT(s3.glitchAbsorbed);
    SENSOR_EXPECT(s3.published.hasMaximizedWindow);
    SENSOR_EXPECT(!stab.HasPendingDrop());

    // 4. Genuine fast exit 200ms after maximizing: held at t = 1.200s, confirmed at t = 1.235s
    auto s4 = stab.Update(desktop, 1.200, false);
    SENSOR_EXPECT(!s4.shouldPublish);
    SENSOR_EXPECT(s4.needsConfirmTimer);
    SENSOR_EXPECT(s4.pendingDropStarted);

    auto s5 = stab.Update(desktop, 1.215, false);
    SENSOR_EXPECT(!s5.shouldPublish);
    SENSOR_EXPECT(s5.needsConfirmTimer);
    SENSOR_EXPECT(!s5.pendingDropStarted);

    auto s6 = stab.Update(desktop, 1.235, false);
    SENSOR_EXPECT(s6.shouldPublish);
    SENSOR_EXPECT(!s6.published.hasMaximizedWindow);
    SENSOR_EXPECT(!s6.glitchAbsorbed);
    SENSOR_EXPECT(!stab.HasPendingDrop());
}

void TestSteadyExitAndImmediateNonDesktopTransitions() {
    tintide::sensors::ClassificationStabilizer stab;

    tintide::sensors::DesktopClassification desktop{};
    tintide::sensors::DesktopClassification maximized{};
    maximized.hasMaximizedWindow = true;
    tintide::sensors::DesktopClassification suppressed{};
    suppressed.isSuppressed = true;
    tintide::sensors::DesktopClassification localized{};
    tintide::DippedWindow snap{};
    snap.left = 0.0f;
    snap.right = 0.5f;
    snap.penetrationPx = 48.0f;
    snap.taskbarHeightPx = 48.0f;
    snap.isSnapped = true;
    localized.dippedWindows.push_back(snap);
    localized.snappedSpanCount = 1;

    // 1. Steady-state Maximized (> 350ms) exits to Desktop with 0ms latency
    (void)stab.Update(maximized, 1.000, false);
    auto steadyExit = stab.Update(desktop, 1.500, false);
    SENSOR_EXPECT(steadyExit.shouldPublish);
    SENSOR_EXPECT(!steadyExit.needsConfirmTimer);
    SENSOR_EXPECT(!steadyExit.published.hasMaximizedWindow);

    // 2. Fullscreen suppression right after maximizing publishes with 0ms latency
    (void)stab.Update(maximized, 2.000, false);
    auto fsEnter = stab.Update(suppressed, 2.080, false);
    SENSOR_EXPECT(fsEnter.shouldPublish);
    SENSOR_EXPECT(!fsEnter.needsConfirmTimer);
    SENSOR_EXPECT(fsEnter.published.isSuppressed);

    // 3. Snap-fit localized window right after maximizing publishes with 0ms latency
    (void)stab.Update(maximized, 3.000, false);
    auto locEnter = stab.Update(localized, 3.080, false);
    SENSOR_EXPECT(locEnter.shouldPublish);
    SENSOR_EXPECT(!locEnter.needsConfirmTimer);
    SENSOR_EXPECT(!locEnter.published.hasMaximizedWindow);
    SENSOR_EXPECT(locEnter.published.dippedWindows.size() == 1);
}

void TestQunsSuppressionPolicyAndFalsePositiveRejection() {
    using tintide::sensors::ShouldSuppressForUserNotification;
    using tintide::sensors::UserNotificationState;

    // 1. QUNS_BUSY(2) must NEVER suppress standalone (exact post-game Progman desktop false positive)
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::Busy, false));
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::Busy, true));

    // 2. QUNS_RUNNING_D3D_FULL_SCREEN(3) suppresses ONLY when foreground is a real app window
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::RunningD3DFullScreen, false));
    SENSOR_EXPECT(ShouldSuppressForUserNotification(UserNotificationState::RunningD3DFullScreen, true));

    // 3. QUNS_NOT_PRESENT(1) (lock screen / screensaver) always suppresses
    SENSOR_EXPECT(ShouldSuppressForUserNotification(UserNotificationState::NotPresent, false));
    SENSOR_EXPECT(ShouldSuppressForUserNotification(UserNotificationState::NotPresent, true));

    // 4. Normal desktop / quiet / UWP / presentation states do not suppress standalone
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::AcceptsNotifications, true));
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::AcceptsNotifications, false));
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::PresentationMode, true));
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::QuietTime, true));
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::App, true));
    SENSOR_EXPECT(!ShouldSuppressForUserNotification(UserNotificationState::Unknown, true));

    // 5. End-to-end: post-game desktop with QUNS_BUSY(2) and only Progman shell marker -> pure Desktop (not suppressed!)
    const auto geom = Make125DpiGeometry();
    tintide::sensors::WindowVelocityTracker vel;
    std::vector<tintide::sensors::ObservedWindow> desktopOnly = {
        {9000, {0, 0, 1920, 1080}, false, true, false, true}
    };
    const bool qunsSuppress = ShouldSuppressForUserNotification(UserNotificationState::Busy, false);
    const auto res = tintide::sensors::EvaluateDesktopWindows(desktopOnly, geom, vel, 10.0, qunsSuppress);
    SENSOR_EXPECT(!res.isSuppressed);
    SENSOR_EXPECT(!res.hasMaximizedWindow);
    SENSOR_EXPECT(res.fullscreenCoverWindowId == 0);
    SENSOR_EXPECT(res.dippedWindows.empty());
    SENSOR_EXPECT(res.primaryPigmentTarget.id == 0);
}

void TestPigmentTargetPriorityAndDualSplitTracking() {
    const auto geom = Make125DpiGeometry();
    tintide::sensors::WindowVelocityTracker vel;

    // 1. Multiple dipped small windows: foreground dipped window takes priority over higher-Z non-foreground
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {101, {100, 600, 700, 1050}, false, false, false, false}, // top Z, dipped, not foreground
            {102, {900, 620, 1500, 1060}, false, true, false, false}, // lower Z, dipped, FOREGROUND
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 1.0, false);
        SENSOR_EXPECT(!res.hasMaximizedWindow);
        SENSOR_EXPECT(!res.hasDualSplit);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 102);
        SENSOR_EXPECT(res.primaryPigmentTarget.isDippedSmallWindow);
    }

    // 2. Side-by-side Win11 dual split screen: merges into full bar and binds left->primary, right->secondary
    //    strictly by spatial position (independent of which pane currently holds foreground focus).
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {201, {0, 0, 960, 1020}, false, false, false, false},     // Left snapped
            {202, {960, 0, 1920, 1020}, false, true, false, false},   // Right snapped (FOREGROUND)
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 2.0, false);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(res.hasDualSplit);
        SENSOR_EXPECT(std::abs(res.splitBoundaryX - 0.5f) < 0.02f);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 201);
        SENSOR_EXPECT(res.secondaryPigmentTarget.id == 202);
        SENSOR_EXPECT(res.primaryPigmentTarget.isSnapped);
        SENSOR_EXPECT(res.secondaryPigmentTarget.isSnapped);

        // Switching foreground focus back to left pane must keep identical slot assignment
        windows[0].isForeground = true;
        windows[1].isForeground = false;
        const auto resFocusLeft = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 2.2, false);
        SENSOR_EXPECT(resFocusLeft.hasDualSplit);
        SENSOR_EXPECT(resFocusLeft.primaryPigmentTarget.id == 201);
        SENSOR_EXPECT(resFocusLeft.secondaryPigmentTarget.id == 202);
    }
}

void TestSnapAndDipTogglesAndBottomTriggerMode() {
    const auto geom = Make125DpiGeometry(); // taskbarRect = [0, 1020, 1920, 1080], dpiScale = 1.25 (tbLogicalH = 48)
    tintide::sensors::WindowVelocityTracker vel;

    // 1. Disabling floating window dip tide suppresses dipped small window while keeping snap-fit active
    {
        tintide::sensors::WindowClassifierOptions opts{};
        opts.enableSnapTide = true;
        opts.enableWindowDipTide = false;

        std::vector<tintide::sensors::ObservedWindow> windows = {
            {301, {1100, 600, 1700, 1060}, false, true, false, false},  // Dipped floating window
            {302, {0, 0, 960, 1020}, false, false, false, false},       // Left-half snapped window
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 1.0, false, opts);
        SENSOR_EXPECT(!res.hasMaximizedWindow);
        SENSOR_EXPECT(res.snappedSpanCount == 1);
        SENSOR_EXPECT(res.dippedWindows.size() == 1);
        SENSOR_EXPECT(res.dippedWindows[0].isSnapped);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 302);
        SENSOR_EXPECT(!res.primaryPigmentTarget.isDippedSmallWindow);
    }

    // 2. Disabling snap tide suppresses both single snap and dual split merge, and never misclassifies
    //    a flush-snapped window (+2px tolerance) as a dipped small window even when dip tide is enabled.
    {
        tintide::sensors::WindowClassifierOptions opts{};
        opts.enableSnapTide = false;
        opts.enableWindowDipTide = true;

        std::vector<tintide::sensors::ObservedWindow> windows = {
            {401, {0, 0, 960, 1022}, false, true, false, false},        // Left-half snapped (+2px flush tol)
            {402, {960, 0, 1920, 1020}, false, false, false, false},    // Right-half snapped
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 2.0, false, opts);
        SENSOR_EXPECT(!res.hasMaximizedWindow);
        SENSOR_EXPECT(!res.hasDualSplit);
        SENSOR_EXPECT(res.snappedSpanCount == 0);
        SENSOR_EXPECT(res.dippedWindows.empty());
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 0);
    }

    // 3. TaskbarBottom trigger mode: mid-taskbar dip does NOT trigger; crossing taskbar bottom DOES trigger
    //    with penetrationPx measured below taskbarRect.bottom.
    {
        tintide::sensors::WindowClassifierOptions opts{};
        opts.enableSnapTide = true;
        opts.enableWindowDipTide = true;
        opts.dipTriggerMode = tintide::sensors::WindowDipTriggerMode::TaskbarBottom;

        // Mid-taskbar (bottom = 1050, still above taskbar bottom 1080) -> ignored
        std::vector<tintide::sensors::ObservedWindow> midTaskbar = {
            {501, {384, 600, 1152, 1050}, false, true, false, false},
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto resMid = tintide::sensors::EvaluateDesktopWindows(midTaskbar, geom, vel, 3.0, false, opts);
        SENSOR_EXPECT(resMid.dippedWindows.empty());
        SENSOR_EXPECT(resMid.primaryPigmentTarget.id == 0);

        // Crossed taskbar bottom by 30 physical px (= 24 logical px @ 125% DPI)
        std::vector<tintide::sensors::ObservedWindow> pastBottom = {
            {501, {384, 660, 1152, 1110}, false, true, false, false},
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto resPast = tintide::sensors::EvaluateDesktopWindows(pastBottom, geom, vel, 3.2, false, opts);
        SENSOR_EXPECT(resPast.dippedWindows.size() == 1);
        SENSOR_EXPECT(!resPast.dippedWindows[0].isSnapped);
        SENSOR_EXPECT(resPast.dippedWindows[0].triggerAtTaskbarBottom);
        SENSOR_EXPECT(std::abs(resPast.dippedWindows[0].penetrationPx - 24.0f) < 0.05f);
        SENSOR_EXPECT(resPast.primaryPigmentTarget.id == 501);
        SENSOR_EXPECT(resPast.primaryPigmentTarget.isDippedSmallWindow);
    }
}

void TestZOrderOcclusionForMaximizedAndFullscreen() {
    const auto geom = Make125DpiGeometry();
    tintide::sensors::WindowVelocityTracker vel;

    // 1. Foreground Left+Right dual split ABOVE an inactive background maximized window:
    //    foreground split panes must win both dual-split mode and pigment targets.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {601, {0, 0, 960, 1020}, false, true, false, false},      // Left snapped (foreground)
            {602, {960, 0, 1920, 1020}, false, false, false, false},  // Right snapped
            {603, {0, 0, 1920, 1020}, true, false, false, false},     // Background maximized
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 1.0, false);
        SENSOR_EXPECT(!res.isSuppressed);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(res.hasDualSplit);
        SENSOR_EXPECT(std::abs(res.splitBoundaryX - 0.5f) < 0.02f);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 601);
        SENSOR_EXPECT(res.secondaryPigmentTarget.id == 602);
    }

    // 2. Single foreground left-half snapped window ABOVE a background maximized window:
    //    left slot = foreground snapped window, right slot = topmost background maximized window.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {611, {0, 0, 960, 1020}, false, true, false, false},      // Left snapped (foreground)
            {612, {0, 0, 1920, 1020}, true, false, false, false},     // Topmost background maximized
            {613, {0, 0, 1920, 1020}, true, false, false, false},     // Lower background maximized
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 2.0, false);
        SENSOR_EXPECT(!res.isSuppressed);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(res.hasDualSplit);
        SENSOR_EXPECT(std::abs(res.splitBoundaryX - 0.5f) < 0.02f);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 611);
        SENSOR_EXPECT(res.secondaryPigmentTarget.id == 612);
    }

    // 3. Single foreground right-half snapped window ABOVE a background maximized window:
    //    left slot = topmost background maximized window, right slot = foreground snapped window.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {621, {960, 0, 1920, 1020}, false, true, false, false},   // Right snapped (foreground)
            {622, {0, 0, 1920, 1020}, true, false, false, false},     // Topmost background maximized
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 3.0, false);
        SENSOR_EXPECT(!res.isSuppressed);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(res.hasDualSplit);
        SENSOR_EXPECT(std::abs(res.splitBoundaryX - 0.5f) < 0.02f);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 622);
        SENSOR_EXPECT(res.secondaryPigmentTarget.id == 621);
    }

    // 4. Maximized window raised ABOVE snapped windows: snapped windows behind it are occluded.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {631, {0, 0, 1920, 1020}, true, true, false, false},      // Topmost maximized (foreground)
            {632, {0, 0, 960, 1020}, false, false, false, false},     // Occluded left snapped
            {633, {960, 0, 1920, 1020}, false, false, false, false},  // Occluded right snapped
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 4.0, false);
        SENSOR_EXPECT(!res.isSuppressed);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(!res.hasDualSplit);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 631);
    }

    // 5. Borderless fullscreen window occluded behind foreground split windows (not foreground):
    //    must NOT suppress, and foreground split windows win.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {641, {0, 0, 960, 1020}, false, true, false, false},      // Left snapped (foreground)
            {642, {960, 0, 1920, 1020}, false, false, false, false},  // Right snapped
            {643, {0, 0, 1920, 1080}, false, false, false, false},    // Background borderless fullscreen
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 5.0, false);
        SENSOR_EXPECT(!res.isSuppressed);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(res.hasDualSplit);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 641);
        SENSOR_EXPECT(res.secondaryPigmentTarget.id == 642);
    }

    // 6. Borderless fullscreen window occluded behind a single foreground left-snapped window:
    //    must NOT suppress; pairs left snapped with the exposed background fullscreen window.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {651, {0, 0, 960, 1020}, false, true, false, false},      // Left snapped (foreground)
            {652, {0, 0, 1920, 1080}, false, false, false, false},    // Background borderless fullscreen
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 6.0, false);
        SENSOR_EXPECT(!res.isSuppressed);
        SENSOR_EXPECT(res.hasMaximizedWindow);
        SENSOR_EXPECT(res.hasDualSplit);
        SENSOR_EXPECT(res.primaryPigmentTarget.id == 651);
        SENSOR_EXPECT(res.secondaryPigmentTarget.id == 652);
    }

    // 7. Borderless fullscreen on primary monitor while user focuses a secondary-monitor window:
    //    secondary-monitor window does not occlude primary monitor -> still suppressed.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {661, {1920, 0, 3840, 1080}, false, true, false, false},  // Secondary monitor window (foreground)
            {662, {0, 0, 1920, 1080}, false, false, false, false},    // Primary monitor borderless fullscreen
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 7.0, false);
        SENSOR_EXPECT(res.isSuppressed);
        SENSOR_EXPECT(res.fullscreenCoverWindowId == 662);
    }

    // 8. Foreground borderless fullscreen with a small topmost PiP window above it on primary monitor:
    //    still suppressed because the fullscreen window is actively foreground.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {671, {1400, 100, 1850, 360}, false, false, false, false}, // Topmost PiP floating window
            {672, {0, 0, 1920, 1080}, false, true, false, false},      // Foreground borderless fullscreen
            {999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto res = tintide::sensors::EvaluateDesktopWindows(windows, geom, vel, 8.0, false);
        SENSOR_EXPECT(res.isSuppressed);
        SENSOR_EXPECT(res.fullscreenCoverWindowId == 672);
    }
}

void TestMultiMonitorIndependentStatesAndCrossMonitorDrag() {
    // Primary on right: [0, 0, 1920, 1080] @ 125% (taskbar 60px)
    const auto primaryGeom = Make125DpiGeometry();
    // Secondary on left: [-1920, 0, 0, 1080] @ 100% (taskbar 48px)
    tintide::sensors::TaskbarGeometry secondaryGeom{};
    secondaryGeom.monitorRect = {-1920, 0, 0, 1080};
    secondaryGeom.workAreaRect = {-1920, 0, 0, 1032};
    secondaryGeom.taskbarRect = {-1920, 1032, 0, 1080};
    secondaryGeom.dpiScale = 1.0f;

    tintide::sensors::WindowVelocityTracker primaryVel;
    tintide::sensors::WindowVelocityTracker secondaryVel;

    // 1. Primary maximized (with 8px Win32 resize border bleed onto secondary), secondary pure desktop:
    //    Primary must be Maximized; Secondary must remain pure Desktop (no false dip/snap/maximize).
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {7001, {-8, -8, 1928, 1028}, true, true, false, false},
            {9999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto pri = tintide::sensors::EvaluateDesktopWindows(windows, primaryGeom, primaryVel, 1.0, false);
        const auto sec = tintide::sensors::EvaluateDesktopWindows(windows, secondaryGeom, secondaryVel, 1.0, false);
        SENSOR_EXPECT(pri.hasMaximizedWindow);
        SENSOR_EXPECT(!pri.isSuppressed);
        SENSOR_EXPECT(!sec.hasMaximizedWindow);
        SENSOR_EXPECT(!sec.isSuppressed);
        SENSOR_EXPECT(sec.dippedWindows.empty());
    }

    // 2. Secondary in borderless F11 fullscreen while Primary has a left-snapped window:
    //    Only Secondary is suppressed; Primary remains active with localized snap tide.
    {
        std::vector<tintide::sensors::ObservedWindow> windows = {
            {7002, {-1920, 0, 0, 1080}, false, true, false, false},  // Fullscreen video on secondary
            {7003, {0, 0, 960, 1020}, false, false, false, false},   // Left-snapped app on primary
            {9999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto pri = tintide::sensors::EvaluateDesktopWindows(windows, primaryGeom, primaryVel, 2.0, false);
        const auto sec = tintide::sensors::EvaluateDesktopWindows(windows, secondaryGeom, secondaryVel, 2.0, false);
        SENSOR_EXPECT(!pri.isSuppressed);
        SENSOR_EXPECT(!pri.hasMaximizedWindow);
        SENSOR_EXPECT(pri.snappedSpanCount == 1);
        SENSOR_EXPECT(pri.dippedWindows.size() == 1);
        SENSOR_EXPECT(sec.isSuppressed);
        SENSOR_EXPECT(sec.fullscreenCoverWindowId == 7002);
    }

    // 3. Vertically stacked dual monitors: Secondary ABOVE Primary ([0, -1080, 1920, 0]).
    //    Maximized window on Primary with 8px top border bleed into y=-8 must NOT maximize or dip Secondary.
    {
        tintide::sensors::TaskbarGeometry upperGeom{};
        upperGeom.monitorRect = {0, -1080, 1920, 0};
        upperGeom.workAreaRect = {0, -1080, 1920, -48};
        upperGeom.taskbarRect = {0, -48, 1920, 0};
        upperGeom.dpiScale = 1.0f;
        tintide::sensors::WindowVelocityTracker upperVel;

        std::vector<tintide::sensors::ObservedWindow> windows = {
            {7004, {-8, -8, 1928, 1028}, true, true, false, false},
            {9999, {0, 0, 1920, 1080}, false, false, false, true}
        };
        const auto upper = tintide::sensors::EvaluateDesktopWindows(windows, upperGeom, upperVel, 3.0, false);
        const auto lower = tintide::sensors::EvaluateDesktopWindows(windows, primaryGeom, primaryVel, 3.0, false);
        SENSOR_EXPECT(lower.hasMaximizedWindow);
        SENSOR_EXPECT(!upper.hasMaximizedWindow);
        SENSOR_EXPECT(!upper.isSuppressed);
        SENSOR_EXPECT(upper.dippedWindows.empty());
    }

    // 4. Cross-monitor dragging: small dipped window drags across x=0 seam from secondary -> primary,
    //    straddling both monitors smoothly, then cleanly clears secondary with zero stuck velocity/dip.
    {
        primaryVel.Clear();
        secondaryVel.Clear();
        double t = 4.0;
        // Straddling x=0: [-300, 600, 300, 1060]
        for (int step = 0; step < 3; ++step) {
            const std::int32_t shift = step * 30;
            std::vector<tintide::sensors::ObservedWindow> windows = {
                {7005, {-300 + shift, 600, 300 + shift, 1060}, false, true, true, false}
            };
            const auto sec = tintide::sensors::EvaluateDesktopWindows(windows, secondaryGeom, secondaryVel, t, false);
            const auto pri = tintide::sensors::EvaluateDesktopWindows(windows, primaryGeom, primaryVel, t, false);
            SENSOR_EXPECT(sec.dippedWindows.size() == 1);
            SENSOR_EXPECT(pri.dippedWindows.size() == 1);
            SENSOR_EXPECT(sec.dippedWindows[0].right == 1.0f);
            SENSOR_EXPECT(pri.dippedWindows[0].left == 0.0f);
            t += 0.016;
        }
        // Fully crossed into primary: [40, 600, 640, 1060]
        {
            std::vector<tintide::sensors::ObservedWindow> windows = {
                {7005, {40, 600, 640, 1060}, false, true, true, false}
            };
            const auto sec = tintide::sensors::EvaluateDesktopWindows(windows, secondaryGeom, secondaryVel, t, false);
            const auto pri = tintide::sensors::EvaluateDesktopWindows(windows, primaryGeom, primaryVel, t, false);
            SENSOR_EXPECT(sec.dippedWindows.empty());
            SENSOR_EXPECT(!sec.hasActiveVelocity);
            SENSOR_EXPECT(pri.dippedWindows.size() == 1);
            SENSOR_EXPECT(pri.hasActiveVelocity);
        }
    }
}

} // namespace

int main() {
    TestMaximizedAndShowDesktopZOrderStop();
    TestSnapFitLocalizedAndDualSnapMerge();
    TestDraggingFloatingWindowDoesNotPrematurelySnap();
    TestDpiPenetrationConversionAndMultiWindowCap();
    TestVelocitySmoothingTeleportClampAndIdleDecay();
    TestFullscreenSuppressionAndEndToEndSimIntegration();
    TestPostMaximizeTransientGlitchAbsorption();
    TestSteadyExitAndImmediateNonDesktopTransitions();
    TestQunsSuppressionPolicyAndFalsePositiveRejection();
    TestPigmentTargetPriorityAndDualSplitTracking();
    TestSnapAndDipTogglesAndBottomTriggerMode();
    TestZOrderOcclusionForMaximizedAndFullscreen();
    TestMultiMonitorIndependentStatesAndCrossMonitorDrag();

    if (gFailures == 0) {
        std::cout << "[PASS] All sensor_tests passed (13 suites).\n";
        return 0;
    }
    std::cerr << "[FAIL] sensor_tests failed with " << gFailures << " failure(s).\n";
    return 1;
}
