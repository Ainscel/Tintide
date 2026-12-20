#include "sensors/palette_extractor.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void Check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

bool Near(float a, float b, float eps = 1e-3f) {
    return std::abs(a - b) <= eps;
}

void AppendPixels(
    std::vector<tintide::sensors::SamplePixel>& dst,
    int count,
    float r,
    float g,
    float b,
    float weight = 1.0f
) {
    for (int i = 0; i < count; ++i) {
        dst.push_back(tintide::sensors::SamplePixel{r, g, b, weight});
    }
}

void TestOklabRoundTripAndPerceptualDistance() {
    const std::vector<tintide::RgbColor> colors = {
        {0.0f, 0.0f, 0.0f},
        {1.0f, 1.0f, 1.0f},
        {0.20f, 0.45f, 0.85f},
        {0.92f, 0.55f, 0.32f},
        {0.18f, 0.72f, 0.44f},
        {0.55f, 0.55f, 0.55f}
    };

    for (const auto& c : colors) {
        const auto lab = tintide::sensors::SrgbToOklab(c);
        const auto back = tintide::sensors::OklabToSrgb(lab);
        Check(Near(c.r, back.r, 0.005f) && Near(c.g, back.g, 0.005f) && Near(c.b, back.b, 0.005f),
              "Oklab round-trip should preserve sRGB channels within 0.005.");
    }

    const float dSame = tintide::sensors::OklabDistance({0.2f, 0.4f, 0.8f}, {0.2f, 0.4f, 0.8f});
    const float dDiff = tintide::sensors::OklabDistance({0.1f, 0.2f, 0.8f}, {0.9f, 0.8f, 0.2f});
    Check(Near(dSame, 0.0f, 1e-5f), "OklabDistance of identical colors must be 0.");
    Check(dDiff > 0.35f, "OklabDistance of contrasting blue vs warm yellow must be large.");
}

void TestWallpaper80BluePlusFour5PercentNoiseFiltered() {
    // Exact scenario raised by user: 80% blue + 4 unrelated colors at 5% each -> NONE of the 5% colors leak in!
    std::vector<tintide::sensors::SamplePixel> pixels;
    AppendPixels(pixels, 80, 0.16f, 0.40f, 0.76f, 2.5f); // 80% blue (taskbar dominant)
    AppendPixels(pixels, 5, 0.95f, 0.10f, 0.10f, 2.5f);  // 5% bright red noise
    AppendPixels(pixels, 5, 0.10f, 0.92f, 0.15f, 2.5f);  // 5% bright green noise
    AppendPixels(pixels, 5, 0.95f, 0.90f, 0.10f, 2.5f);  // 5% bright yellow noise
    AppendPixels(pixels, 5, 0.88f, 0.12f, 0.88f, 2.5f);  // 5% bright magenta noise

    const auto wp = tintide::sensors::ExtractWallpaperPalette(pixels);

    // All 5 slots must remain cohesive blue-family (blue channel clearly dominates red/green in base & weave)
    Check(wp.deep.b > wp.deep.r && wp.deep.b > wp.deep.g, "80% blue: deep slot must stay blue-family.");
    Check(wp.blue.b > wp.blue.r && wp.blue.b > wp.blue.g, "80% blue: blue slot must stay blue-family.");
    Check(wp.skyMist.b > wp.skyMist.r, "80% blue: skyMist slot must stay blue-family.");
    Check(wp.lavender.b > wp.lavender.r && wp.lavender.b > wp.lavender.g,
          "80% blue: lavender must NOT pick up 5% red/green/yellow noise.");

    // Must not pull in bright red/green/yellow noise into peach either
    const float dRed = tintide::sensors::OklabDistance(wp.peach, {0.95f, 0.10f, 0.10f});
    const float dGreen = tintide::sensors::OklabDistance(wp.peach, {0.10f, 0.92f, 0.15f});
    Check(dRed > 0.25f && dGreen > 0.25f, "80% blue: peach slot must NOT pick up 5% noise colors.");

    // Painterly lightness hierarchy: deep < blue < skyMist
    const auto labDeep = tintide::sensors::SrgbToOklab(wp.deep);
    const auto labBlue = tintide::sensors::SrgbToOklab(wp.blue);
    const auto labSky = tintide::sensors::SrgbToOklab(wp.skyMist);
    Check(labDeep.L + 0.06f < labBlue.L && labBlue.L + 0.08f < labSky.L,
          "80% blue: must synthesize crisp deep < blue < skyMist gradient.");
}

void TestWallpaperMultiColor603010AndTaskbarWeightDominance() {
    // 55% deep teal-blue (taskbar) + 28% warm sunset orange + 17% dusty violet
    std::vector<tintide::sensors::SamplePixel> pixels;
    AppendPixels(pixels, 55, 0.14f, 0.38f, 0.56f, 2.5f);
    AppendPixels(pixels, 28, 0.88f, 0.48f, 0.28f, 2.5f);
    AppendPixels(pixels, 17, 0.58f, 0.40f, 0.72f, 2.5f);

    const auto wp = tintide::sensors::ExtractWallpaperPalette(pixels);
    // Primary base stays cool teal-blue
    Check(wp.blue.b > wp.blue.r, "60-30-10: primary blue slot should stay anchored to 55% cool teal-blue.");
    // Secondary (28% warm orange) enters lavender slot
    Check(wp.lavender.r > wp.lavender.b, "60-30-10: 28% warm secondary should populate lavender slot.");
    // Third (17% violet) enters peach slot
    Check(wp.peach.b > wp.peach.g, "60-30-10: 17% violet accent should populate peach slot.");

    // Weight test: taskbar-inside pixels (weight 2.5) override equal-count above-taskbar pixels (weight 1.0)
    std::vector<tintide::sensors::SamplePixel> weighted;
    AppendPixels(weighted, 50, 0.15f, 0.48f, 0.32f, 2.5f); // Taskbar inside: forest green (71% weight)
    AppendPixels(weighted, 50, 0.85f, 0.30f, 0.25f, 1.0f); // Above taskbar: warm red (29% weight)
    const auto wpWeighted = tintide::sensors::ExtractWallpaperPalette(weighted);
    Check(wpWeighted.blue.g > wpWeighted.blue.r,
          "Weighting: taskbar-inside area (weight 2.5) must dominate primary river bed over above-taskbar pixels.");
}

void TestMonochromeDarkAndNeonWallpaperProtection() {
    // Pure black wallpaper: must not collapse into dead (0,0,0) sludge
    std::vector<tintide::sensors::SamplePixel> blackPixels;
    AppendPixels(blackPixels, 64, 0.01f, 0.01f, 0.01f, 1.0f);
    const auto wpBlack = tintide::sensors::ExtractWallpaperPalette(blackPixels);
    const auto lDeep = tintide::sensors::SrgbToOklab(wpBlack.deep).L;
    const auto lSky = tintide::sensors::SrgbToOklab(wpBlack.skyMist).L;
    Check(lDeep >= 0.18f && lSky >= lDeep + 0.18f,
          "Monochrome dark: must maintain visible deep-to-skyMist gradient above dead-black floor.");

    // Extreme neon magenta wallpaper: chroma must be softly tamed (anti-neon protection)
    std::vector<tintide::sensors::SamplePixel> neonPixels;
    AppendPixels(neonPixels, 64, 1.0f, 0.0f, 1.0f, 1.0f);
    const auto wpNeon = tintide::sensors::ExtractWallpaperPalette(neonPixels);
    const float cBlue = tintide::sensors::OklabChroma(tintide::sensors::SrgbToOklab(wpNeon.blue));
    const float cSky = tintide::sensors::OklabChroma(tintide::sensors::SrgbToOklab(wpNeon.skyMist));
    Check(cBlue < 0.18f && cSky < 0.15f,
          "Neon clamp: wallpaper river streams must tame extreme neon chroma.");
}

void TestWindowHighFidelityAndMidRgbSynthesis() {
    const tintide::WallpaperPalette wp{};

    // 1. Pure white document window: winRgb stays faithful white; midRgb becomes slightly tinted/darker bridge
    std::vector<tintide::sensors::SamplePixel> whiteWin;
    AppendPixels(whiteWin, 64, 0.99f, 0.99f, 0.99f, 1.0f);
    const auto palWhite = tintide::sensors::ExtractWindowPalette(whiteWin, wp);
    Check(palWhite.winRgb.r > 0.96f && palWhite.winRgb.g > 0.96f && palWhite.winRgb.b > 0.96f,
          "White window: winRgb must stay high-fidelity white for seamless edge melt.");
    Check(tintide::sensors::SrgbToOklab(palWhite.midRgb).L < tintide::sensors::SrgbToOklab(palWhite.winRgb).L - 0.03f,
          "White window: midRgb should gently separate below pure white.");

    // 2. Dark editor window (#141820): winRgb stays dark; midRgb lifts slightly with wallpaper harmony
    std::vector<tintide::sensors::SamplePixel> darkWin;
    AppendPixels(darkWin, 64, 0.08f, 0.10f, 0.14f, 1.0f);
    const auto palDark = tintide::sensors::ExtractWindowPalette(darkWin, wp);
    const float lWinDark = tintide::sensors::SrgbToOklab(palDark.winRgb).L;
    const float lMidDark = tintide::sensors::SrgbToOklab(palDark.midRgb).L;
    Check(lWinDark < 0.25f, "Dark window: winRgb must stay faithfully dark for seamless top edge.");
    Check(lMidDark > lWinDark + 0.08f, "Dark window: midRgb must lift to avoid dead-black mid ribbon.");

    // 3. Fallback palette for unreadable/elevated window must be harmonious and finite
    const auto fallback = tintide::sensors::MakeWallpaperFallbackWindowPalette(wp);
    Check(fallback.winRgb.b >= fallback.winRgb.r, "Fallback: should harmonize with cool blue wallpaper.");
}

void TestDualThresholdOklabDebouncer() {
    tintide::sensors::WindowPaletteDebouncer debouncer;

    const tintide::WindowPalette whitePal{{0.98f, 0.98f, 0.99f}, {0.82f, 0.88f, 0.95f}};
    const tintide::WindowPalette tinyScrollDrift{{0.96f, 0.96f, 0.97f}, {0.81f, 0.87f, 0.94f}};
    const tintide::WindowPalette darkPal{{0.12f, 0.15f, 0.22f}, {0.26f, 0.34f, 0.50f}};
    const tintide::WindowPalette warmPal{{0.96f, 0.88f, 0.76f}, {0.88f, 0.72f, 0.58f}};

    // First sample always commits
    auto r0 = debouncer.Observe(100, whitePal);
    Check(r0.shouldCommit, "Debouncer: initial observation must commit.");

    // Small same-window drift (webpage scroll) must NOT trigger swap
    auto r1 = debouncer.Observe(100, tinyScrollDrift);
    auto r2 = debouncer.Observe(100, tinyScrollDrift);
    Check(!r1.shouldCommit && !r2.shouldCommit, "Debouncer: small same-HWND color drift must be ignored.");

    // Large same-window color change (e.g., switching dark tab in browser): 1st sample waits (HasPending=true), 2nd commits
    auto r3 = debouncer.Observe(100, darkPal);
    Check(!r3.shouldCommit && debouncer.HasPending(), "Debouncer: first large same-HWND change must mark HasPending.");
    auto r4 = debouncer.Observe(100, darkPal);
    Check(r4.shouldCommit && !debouncer.HasPending(), "Debouncer: second consecutive consistent same-HWND change must commit.");

    // Deliberate dipped-window drag on same HWND (agileCommit=true): commits IMMEDIATELY in 1 sample
    auto rDrag = debouncer.Observe(100, whitePal, true);
    Check(rDrag.shouldCommit && !debouncer.HasPending(), "Debouncer: agileCommit on same HWND must commit immediately.");

    // Cross-HWND switch (switching to different app window): commits IMMEDIATELY in 1 sample
    auto r5 = debouncer.Observe(200, warmPal);
    Check(r5.shouldCommit, "Debouncer: cross-HWND switch with distinct color must commit immediately.");
    Check(debouncer.CommittedWindowId() == 200, "Debouncer: committedWindowId must update to 200.");
}

void TestAdaptiveBorderDetectionHybridVsEdgeAndStartOffset() {
    const tintide::WallpaperPalette wp{};

    // Synthetic Edge-like window:
    // dist=0       : 1px dark gray DWM outline (0.25, 0.25, 0.25)
    // dist=1..7    : 7px uniform light-gray Edge rounded bottom bezel (0.91, 0.92, 0.93)
    // dist=8..36   : dark Steam webpage (0.11, 0.16, 0.22) + small 3-pixel light left sidebar (should be ignored by median!)
    std::vector<tintide::sensors::WindowStripRow> edgeRows;
    for (int d = 0; d <= 36; ++d) {
        tintide::sensors::WindowStripRow row{};
        row.distFromBottomPx = d;
        if (d == 0) {
            AppendPixels(row.pixels, 32, 0.25f, 0.25f, 0.25f, 1.0f);
        } else if (d <= 7) {
            AppendPixels(row.pixels, 32, 0.91f, 0.92f, 0.93f, 1.0f);
        } else {
            AppendPixels(row.pixels, 3, 0.92f, 0.92f, 0.94f, 1.0f);  // narrow left sidebar
            AppendPixels(row.pixels, 29, 0.11f, 0.16f, 0.22f, 1.0f); // dark Steam page
        }
        edgeRows.push_back(std::move(row));
    }

    // 1. startPx=1 + Hybrid mode: detects 7px white bezel, winRgb=white bezel, midRgb=dark Steam blue!
    const auto hybridRes = tintide::sensors::ExtractWindowPaletteAdaptive(
        edgeRows,
        wp,
        tintide::sensors::WindowSampleMode::Hybrid,
        1,
        12
    );
    Check(hybridRes.detectedDistinctBorder, "Adaptive(hybrid,start=1): must detect distinct Edge bottom border.");
    Check(hybridRes.detectedBorderHeightPx == 7, "Adaptive(hybrid,start=1): expected border height 7px.");
    Check(hybridRes.contentStartDistPx == 8, "Adaptive(hybrid,start=1): expected contentStartDistPx=8.");
    Check(tintide::sensors::SrgbToOklab(hybridRes.palette.winRgb).L > 0.85f,
          "Adaptive(hybrid): winRgb must faithfully match light Edge border for seamless top melt.");
    Check(tintide::sensors::SrgbToOklab(hybridRes.palette.midRgb).L < 0.35f &&
          hybridRes.palette.midRgb.b > hybridRes.palette.midRgb.r,
          "Adaptive(hybrid): midRgb must capture dark blue Steam content after skipping border.");

    // 2. startPx=1 + EdgeOnly mode: both winRgb and midRgb stay light border-family (no dark page bleed)
    const auto edgeOnlyRes = tintide::sensors::ExtractWindowPaletteAdaptive(
        edgeRows,
        wp,
        tintide::sensors::WindowSampleMode::EdgeOnly,
        1,
        12
    );
    Check(edgeOnlyRes.detectedDistinctBorder && edgeOnlyRes.detectedBorderHeightPx == 7,
          "Adaptive(edge,start=1): must detect same 7px border.");
    Check(tintide::sensors::SrgbToOklab(edgeOnlyRes.palette.winRgb).L > 0.85f &&
          tintide::sensors::SrgbToOklab(edgeOnlyRes.palette.midRgb).L > 0.72f,
          "Adaptive(edge): both winRgb and midRgb must stay light border-adjacent tones.");

    // 3. startPx=0: starts at row 0 (dark 1px DWM outline) and immediately sees jump at row 1
    const auto start0Res = tintide::sensors::ExtractWindowPaletteAdaptive(
        edgeRows,
        wp,
        tintide::sensors::WindowSampleMode::EdgeOnly,
        0,
        12
    );
    Check(start0Res.detectedDistinctBorder && start0Res.detectedBorderHeightPx == 1,
          "Adaptive(start=0): row 0 dark outline should be detected as 1px border.");
    Check(tintide::sensors::SrgbToOklab(start0Res.palette.winRgb).L < 0.45f,
          "Adaptive(start=0): winRgb must reflect row 0 dark outline.");

    // 4. Uniform borderless dark window: no jump within 12px -> detectedDistinctBorder=false, Hybrid == EdgeOnly
    std::vector<tintide::sensors::WindowStripRow> uniformRows;
    for (int d = 0; d <= 36; ++d) {
        tintide::sensors::WindowStripRow row{};
        row.distFromBottomPx = d;
        AppendPixels(row.pixels, 24, 0.12f, 0.14f, 0.18f, 1.0f);
        uniformRows.push_back(std::move(row));
    }
    const auto uHybrid = tintide::sensors::ExtractWindowPaletteAdaptive(
        uniformRows, wp, tintide::sensors::WindowSampleMode::Hybrid, 1, 12
    );
    const auto uEdge = tintide::sensors::ExtractWindowPaletteAdaptive(
        uniformRows, wp, tintide::sensors::WindowSampleMode::EdgeOnly, 1, 12
    );
    Check(!uHybrid.detectedDistinctBorder && !uEdge.detectedDistinctBorder,
          "Adaptive(uniform): borderless window must report detectedDistinctBorder=false.");
    Check(tintide::sensors::OklabDistance(uHybrid.palette.winRgb, uEdge.palette.winRgb) < 0.005f &&
          tintide::sensors::OklabDistance(uHybrid.palette.midRgb, uEdge.palette.midRgb) < 0.005f,
          "Adaptive(uniform): Hybrid and EdgeOnly must match when no distinct border exists.");
}

void TestDebounceLevel0To10MonotonicityAndBehavior() {
    // 1. Profile parameters must be strictly monotonically non-decreasing from level 0 to level 10
    auto prev = tintide::sensors::ResolveDebounceProfile(0);
    Check(prev.requiredStableSamples == 1, "Debounce level 0 must commit on 1 sample.");
    for (int lvl = 1; lvl <= 10; ++lvl) {
        const auto cur = tintide::sensors::ResolveDebounceProfile(lvl);
        Check(cur.crossWindowThreshold >= prev.crossWindowThreshold, "crossWindowThreshold must be monotonic.");
        Check(cur.sameWindowThreshold >= prev.sameWindowThreshold, "sameWindowThreshold must be monotonic.");
        Check(cur.requiredStableSamples >= prev.requiredStableSamples, "requiredStableSamples must be monotonic.");
        Check(cur.recheckIntervalMs >= prev.recheckIntervalMs, "recheckIntervalMs must be monotonic.");
        Check(cur.pendingConfirmIntervalMs >= prev.pendingConfirmIntervalMs, "pendingConfirmIntervalMs must be monotonic.");
        prev = cur;
    }
    Check(prev.requiredStableSamples == 4, "Debounce level 10 must require 4 consecutive stable confirmations.");

    const tintide::WindowPalette whitePal{{0.98f, 0.98f, 0.99f}, {0.82f, 0.88f, 0.95f}};
    const tintide::WindowPalette darkPal{{0.12f, 0.15f, 0.22f}, {0.26f, 0.34f, 0.50f}};

    // 2. Level 0 (no debounce): same-HWND color change commits immediately on 1st sample
    tintide::sensors::WindowPaletteDebouncer d0;
    d0.SetLevel(0);
    (void)d0.Observe(100, whitePal);
    const auto r0 = d0.Observe(100, darkPal);
    Check(r0.shouldCommit && !d0.HasPending(), "Level 0: same-HWND change must commit immediately on 1st sample.");

    // 3. Level 10 (heavy debounce): same-HWND change waits through 3 samples and commits on 4th
    tintide::sensors::WindowPaletteDebouncer d10;
    d10.SetLevel(10);
    (void)d10.Observe(100, whitePal);
    Check(!d10.Observe(100, darkPal).shouldCommit && d10.HasPending(), "Level 10: sample 1 must remain pending.");
    Check(!d10.Observe(100, darkPal).shouldCommit && d10.HasPending(), "Level 10: sample 2 must remain pending.");
    Check(!d10.Observe(100, darkPal).shouldCommit && d10.HasPending(), "Level 10: sample 3 must remain pending.");
    Check(d10.Observe(100, darkPal).shouldCommit && !d10.HasPending(), "Level 10: sample 4 must commit.");
}

} // namespace

int main() {
    TestOklabRoundTripAndPerceptualDistance();
    TestWallpaper80BluePlusFour5PercentNoiseFiltered();
    TestWallpaperMultiColor603010AndTaskbarWeightDominance();
    TestMonochromeDarkAndNeonWallpaperProtection();
    TestWindowHighFidelityAndMidRgbSynthesis();
    TestDualThresholdOklabDebouncer();
    TestAdaptiveBorderDetectionHybridVsEdgeAndStartOffset();
    TestDebounceLevel0To10MonotonicityAndBehavior();

    if (gFailures == 0) {
        std::cout << "[PASS] All palette_tests passed (8 suites).\n";
        return 0;
    }
    std::cerr << "[FAIL] palette_tests failed with " << gFailures << " failure(s).\n";
    return 1;
}
