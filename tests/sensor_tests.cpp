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

} // namespace

int main() {
    TestMaximizedAndShowDesktopZOrderStop();
    TestSnapFitLocalizedAndDualSnapMerge();
    TestDraggingFloatingWindowDoesNotPrematurelySnap();
    TestDpiPenetrationConversionAndMultiWindowCap();
    TestVelocitySmoothingTeleportClampAndIdleDecay();
    TestFullscreenSuppressionAndEndToEndSimIntegration();

    if (gFailures == 0) {
        std::cout << "[PASS] All sensor_tests passed (6 suites).\n";
        return 0;
    }
    std::cerr << "[FAIL] sensor_tests failed with " << gFailures << " failure(s).\n";
    return 1;
}
