#include "core/config_codec.hpp"

#include <cmath>
#include <iostream>
#include <string>

namespace {

int gFailures = 0;

void Check(bool cond, const std::string& message) {
    if (!cond) {
        std::cerr << "[FAIL] " << message << "\n";
        ++gFailures;
    }
}

bool Near(float a, float b, float eps = 1e-3f) {
    return std::abs(a - b) <= eps;
}

void TestDefaultRoundTrip() {
    tintide::AppConfig defaults{};
    const std::string json = tintide::SerializeConfigJson(defaults);
    Check(json.find("\"preview\"") == std::string::npos, "RoundTrip: serialized JSON must not contain legacy preview block.");

    const tintide::ConfigParseResult res = tintide::ParseConfigJson(json);
    Check(res.ok, "RoundTrip: default serialized JSON must parse cleanly: " + res.error);
    Check(!res.hasMissingCanonicalFields, "RoundTrip: default serialized JSON must have zero missing canonical fields.");
    Check(res.warnings.empty(), "RoundTrip: default serialized JSON must produce zero warnings.");
    Check(Near(res.config.flowSpeed, defaults.flowSpeed), "RoundTrip: flowSpeed mismatch.");
    Check(Near(res.config.laziness, defaults.laziness), "RoundTrip: laziness mismatch.");
    Check(Near(res.config.tideSlopeWidth, defaults.tideSlopeWidth), "RoundTrip: tideSlopeWidth mismatch.");
    Check(res.config.windowColorPercent == defaults.windowColorPercent, "RoundTrip: windowColorPercent mismatch.");
    Check(Near(res.config.streamSharpness, defaults.streamSharpness), "RoundTrip: streamSharpness mismatch.");
    Check(res.config.enableShoreline == defaults.enableShoreline, "RoundTrip: enableShoreline mismatch.");
    Check(res.config.shorelineMinPx == defaults.shorelineMinPx, "RoundTrip: shorelineMinPx mismatch.");
    Check(res.config.shorelineMaxPx == defaults.shorelineMaxPx, "RoundTrip: shorelineMaxPx mismatch.");
    Check(res.config.enableSnapTide == defaults.enableSnapTide, "RoundTrip: enableSnapTide mismatch.");
    Check(res.config.enableWindowDipTide == defaults.enableWindowDipTide, "RoundTrip: enableWindowDipTide mismatch.");
    Check(res.config.windowDipTriggerMode == defaults.windowDipTriggerMode, "RoundTrip: windowDipTriggerMode mismatch.");
    Check(res.config.enableBowWave == defaults.enableBowWave, "RoundTrip: enableBowWave mismatch.");
    Check(res.config.trayReadabilityMode == defaults.trayReadabilityMode, "RoundTrip: trayReadabilityMode mismatch.");
    Check(res.config.colorMode == defaults.colorMode, "RoundTrip: colorMode mismatch.");
    Check(
        res.config.wallpaperSampleMode == defaults.wallpaperSampleMode,
        "RoundTrip: wallpaperSampleMode mismatch."
    );
    Check(res.config.windowSampleMode == defaults.windowSampleMode, "RoundTrip: windowSampleMode mismatch.");
    Check(res.config.windowBorderStartPx == defaults.windowBorderStartPx, "RoundTrip: windowBorderStartPx mismatch.");
    Check(res.config.colorDebounceLevel == defaults.colorDebounceLevel, "RoundTrip: colorDebounceLevel mismatch.");
    Check(res.config.colorPreset == defaults.colorPreset, "RoundTrip: colorPreset mismatch.");
    Check(res.config.wallpaperColorPreset == defaults.wallpaperColorPreset, "RoundTrip: wallpaperColorPreset mismatch.");
    Check(Near(res.config.submergedFullDepth, defaults.submergedFullDepth), "RoundTrip: submergedFullDepth mismatch.");
    Check(Near(res.config.windowPigmentStartTide, defaults.windowPigmentStartTide), "RoundTrip: windowPigmentStartTide mismatch.");
    Check(Near(res.config.slopeFlowFollow, defaults.slopeFlowFollow), "RoundTrip: slopeFlowFollow mismatch.");
    Check(res.config.autoCheckUpdate == defaults.autoCheckUpdate, "RoundTrip: autoCheckUpdate mismatch.");
    Check(res.config.updateNotifyMode == defaults.updateNotifyMode, "RoundTrip: updateNotifyMode mismatch.");
    Check(res.config.lastNotifiedUpdateTag == defaults.lastNotifiedUpdateTag, "RoundTrip: lastNotifiedUpdateTag mismatch.");
    Check(res.config.enableVerboseLogs == defaults.enableVerboseLogs, "RoundTrip: enableVerboseLogs mismatch.");
}

void TestBomPartialAndLegacyPreviewIgnored() {
    const std::string bomJson =
        "\xEF\xBB\xBF{\n"
        "  \"colorPreset\": \"warm\",\n"
        "  \"enableTrayClamp\": false,\n"
        "  \"futureNested\": {\"arr\": [1, true, null, \"ok\"], \"x\": -3.5e1},\n"
        "  \"preview\": {\n"
        "    \"mode\": \"dip\",\n"
        "    \"themeMode\": \"light\",\n"
        "    \"dipLeft\": 0.15,\n"
        "    \"dipRight\": 0.55,\n"
        "    \"dipDepthPx\": 32.5,\n"
        "    \"extraFlag\": true\n"
        "  }\n"
        "}\n";

    const tintide::ConfigParseResult res = tintide::ParseConfigJson(bomJson);
    Check(res.ok, "LegacyPreview: parse should succeed: " + res.error);
    Check(res.hasMissingCanonicalFields, "LegacyPreview: partial/legacy config must flag hasMissingCanonicalFields.");
    Check(res.warnings.empty(), "LegacyPreview: legacy preview & unknown keys must be ignored silently with zero warnings.");
    Check(Near(res.config.flowSpeed, 0.28f), "LegacyPreview: omitted flowSpeed should keep default 0.28.");
    Check(Near(res.config.tideSlopeWidth, 2.00f), "LegacyPreview: omitted tideSlopeWidth should keep default 2.00.");
    Check(res.config.colorPreset == "warm", "LegacyPreview: colorPreset should be 'warm'.");
    Check(res.config.wallpaperColorPreset == "blue", "LegacyPreview: omitted wallpaperColorPreset should keep default 'blue'.");
    Check(res.config.shorelineMinPx == 0 && res.config.shorelineMaxPx == 5, "LegacyPreview: omitted shoreline range should default to 0..5.");
    Check(res.config.trayReadabilityMode == "off", "LegacyPreview: legacy enableTrayClamp=false should map to trayReadabilityMode='off'.");
    Check(res.config.enableSnapTide, "LegacyPreview: omitted enableSnapTide should keep default true.");
    Check(res.config.enableWindowDipTide, "LegacyPreview: omitted enableWindowDipTide should keep default true.");
    Check(res.config.windowDipTriggerMode == "top", "LegacyPreview: omitted windowDipTriggerMode should keep default 'top'.");
    Check(res.config.autoCheckUpdate, "LegacyPreview: omitted autoCheckUpdate should keep default true.");
    Check(res.config.updateNotifyMode == "once", "LegacyPreview: omitted updateNotifyMode should keep default 'once'.");
    Check(res.config.lastNotifiedUpdateTag.empty(), "LegacyPreview: omitted lastNotifiedUpdateTag should default to empty.");
    Check(!res.config.enableVerboseLogs, "LegacyPreview: omitted enableVerboseLogs should keep default false.");
}

void TestRangeClampingAndWarnings() {
    const std::string outOfRangeJson = R"JSON({
        "flowSpeed": 9.5,
        "laziness": 0.05,
        "tideSlopeWidth": 8.0,
        "windowColorPercent": 99,
        "streamSharpness": -0.5,
        "shorelineMinPx": -3,
        "shorelineMaxPx": 40,
        "enableSnapTide": false,
        "enableWindowDipTide": false,
        "windowDipTriggerMode": "middle",
        "colorMode": "rainbow",
        "wallpaperSampleMode": "invalidScope",
        "windowSampleMode": "invalidMode",
        "windowBorderStartPx": 5,
        "colorDebounceLevel": 99,
        "colorPreset": "neon",
        "submergedFullDepth": 0.10,
        "windowPigmentStartTide": 0.95,
        "slopeFlowFollow": 1.80
    })JSON";

    const tintide::ConfigParseResult res = tintide::ParseConfigJson(outOfRangeJson);
    Check(res.ok, "RangeClamp: structurally valid JSON should parse with warnings: " + res.error);
    Check(res.warnings.size() == 17, "RangeClamp: expected exactly 17 warnings for clamped/unknown values.");
    Check(Near(res.config.flowSpeed, 1.00f), "RangeClamp: flowSpeed should clamp to 1.00.");
    Check(Near(res.config.laziness, 0.40f), "RangeClamp: laziness should clamp to 0.40.");
    Check(Near(res.config.tideSlopeWidth, 5.00f), "RangeClamp: tideSlopeWidth should clamp to 5.00.");
    Check(res.config.windowColorPercent == 75, "RangeClamp: windowColorPercent should clamp to 75.");
    Check(Near(res.config.streamSharpness, 0.00f), "RangeClamp: streamSharpness should clamp to 0.00.");
    Check(res.config.shorelineMinPx == 0, "RangeClamp: shorelineMinPx=-3 should clamp to 0.");
    Check(res.config.shorelineMaxPx == 20, "RangeClamp: shorelineMaxPx=40 should clamp to 20.");
    Check(!res.config.enableSnapTide, "RangeClamp: enableSnapTide should parse false.");
    Check(!res.config.enableWindowDipTide, "RangeClamp: enableWindowDipTide should parse false.");
    Check(res.config.windowDipTriggerMode == "top", "RangeClamp: unknown windowDipTriggerMode should fall back to 'top'.");
    Check(res.config.colorMode == "live", "RangeClamp: unknown colorMode should fall back to default 'live'.");
    Check(res.config.wallpaperSampleMode == "taskbar", "RangeClamp: unknown wallpaperSampleMode should fall back to 'taskbar'.");
    Check(res.config.windowSampleMode == "hybrid", "RangeClamp: unknown windowSampleMode should fall back to 'hybrid'.");
    Check(res.config.windowBorderStartPx == 1, "RangeClamp: windowBorderStartPx=5 should clamp to 1.");
    Check(res.config.colorDebounceLevel == 10, "RangeClamp: colorDebounceLevel=99 should clamp to 10.");
    Check(res.config.colorPreset == "white", "RangeClamp: unknown colorPreset should fall back to default 'white'.");
    Check(Near(res.config.submergedFullDepth, 0.50f), "RangeClamp: submergedFullDepth should clamp to 0.50.");
    Check(Near(res.config.windowPigmentStartTide, 0.70f), "RangeClamp: windowPigmentStartTide should clamp to 0.70.");
    Check(Near(res.config.slopeFlowFollow, 1.00f), "RangeClamp: slopeFlowFollow should clamp to 1.00.");

    // Inverted shoreline bounds (min > max) must be normalized with a warning
    {
        const auto inv = tintide::ParseConfigJson(R"JSON({"shorelineMinPx": 12, "shorelineMaxPx": 4})JSON");
        Check(inv.ok, "ShorelineOrder: inverted bounds should still parse cleanly.");
        Check(inv.config.shorelineMinPx == 4 && inv.config.shorelineMaxPx == 4, "ShorelineOrder: min should clamp down to max.");
        Check(inv.warnings.size() == 1, "ShorelineOrder: expected 1 warning for min > max.");
    }
    // Only shorelineMinPx specified above default max (5) should raise max to match
    {
        const auto raised = tintide::ParseConfigJson(R"JSON({"shorelineMinPx": 9})JSON");
        Check(raised.ok, "ShorelineOrder: min-only above default max should parse cleanly.");
        Check(raised.config.shorelineMinPx == 9 && raised.config.shorelineMaxPx == 9, "ShorelineOrder: omitted max should rise to match explicit min.");
        Check(raised.warnings.size() == 1, "ShorelineOrder: expected 1 warning when raising omitted max.");
    }
}

void TestMalformedAndTypeErrorsRejected() {
    // Missing comma
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"flowSpeed": 0.3 "laziness": 1.0})JSON");
        Check(!res.ok && !res.error.empty(), "Malformed: missing comma must fail with error message.");
    }
    // Wrong field type (string instead of number)
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"flowSpeed": "fast"})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: string for flowSpeed must fail.");
    }
    // Wrong field type for tideSlopeWidth
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"tideSlopeWidth": "wide"})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: string for tideSlopeWidth must fail.");
    }
    // Wrong field type (number instead of bool)
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"enableShoreline": 1})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: number for enableShoreline must fail.");
    }
    // Wrong field type for shorelineMinPx / shorelineMaxPx
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"shorelineMinPx": "low"})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: string for shorelineMinPx must fail.");
    }
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"shorelineMaxPx": true})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: bool for shorelineMaxPx must fail.");
    }
    // Wrong field type for autoCheckUpdate
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"autoCheckUpdate": "yes"})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: string for autoCheckUpdate must fail.");
    }
    // Wrong colorPreset / wallpaperColorPreset type
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"colorPreset": 123})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: number for colorPreset must fail.");
    }
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"wallpaperColorPreset": 123})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: number for wallpaperColorPreset must fail.");
    }
    // WallpaperColorPreset round-trip & unknown fallback
    {
        for (const char* preset : {"blue", "warm", "dark", "mint"}) {
            tintide::AppConfig cfg{};
            cfg.wallpaperColorPreset = preset;
            const std::string json = tintide::SerializeConfigJson(cfg);
            const auto parsed = tintide::ParseConfigJson(json);
            Check(
                parsed.ok && parsed.config.wallpaperColorPreset == preset && !parsed.hasMissingCanonicalFields,
                "WallpaperColorPreset round-trip failed."
            );
        }
        const auto unknownRes = tintide::ParseConfigJson(R"JSON({"wallpaperColorPreset": "neon"})JSON");
        Check(
            unknownRes.ok && unknownRes.config.wallpaperColorPreset == "blue" && !unknownRes.warnings.empty(),
            "Unknown wallpaperColorPreset must fall back to 'blue' with warning."
        );
    }
    // Trailing garbage
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"flowSpeed": 0.3} trailing)JSON");
        Check(!res.ok && !res.error.empty(), "Malformed: trailing tokens must fail.");
    }
    // Empty input
    {
        const auto res = tintide::ParseConfigJson("");
        Check(!res.ok && !res.error.empty(), "Malformed: empty text must fail.");
    }
    // WallpaperSampleMode round-trip, legacy wallpaperSampleAboveTaskbar migration & type check
    {
        for (const char* mode : {"taskbar", "whole", "focal"}) {
            tintide::AppConfig cfg{};
            cfg.wallpaperSampleMode = mode;
            const std::string json = tintide::SerializeConfigJson(cfg);
            const auto parsed = tintide::ParseConfigJson(json);
            Check(
                parsed.ok && parsed.config.wallpaperSampleMode == mode && !parsed.hasMissingCanonicalFields,
                "WallpaperSampleMode round-trip failed."
            );
        }
        const auto legacyRes = tintide::ParseConfigJson(R"JSON({"wallpaperSampleAboveTaskbar": true})JSON");
        Check(
            legacyRes.ok &&
                legacyRes.config.wallpaperSampleMode == "taskbar" &&
                legacyRes.warnings.empty() &&
                legacyRes.hasMissingCanonicalFields,
            "Legacy wallpaperSampleAboveTaskbar must migrate silently to 'taskbar' and flag canonical rewrite."
        );
        const auto badTypeWp = tintide::ParseConfigJson(R"JSON({"wallpaperSampleMode": false})JSON");
        Check(!badTypeWp.ok && !badTypeWp.error.empty(), "TypeError: bool for wallpaperSampleMode must fail.");
    }
    // PerformanceMode round-trip & unknown value fallback
    {
        for (const char* mode : {"smooth", "eco", "ultra_eco"}) {
            tintide::AppConfig cfg{};
            cfg.performanceMode = mode;
            const std::string json = tintide::SerializeConfigJson(cfg);
            const auto parsed = tintide::ParseConfigJson(json);
            Check(parsed.ok && parsed.config.performanceMode == mode && !parsed.hasMissingCanonicalFields,
                  "PerformanceMode round-trip failed.");
        }
        const auto unknownRes = tintide::ParseConfigJson(R"JSON({"performanceMode": "turbo"})JSON");
        Check(unknownRes.ok && unknownRes.config.performanceMode == "smooth" && !unknownRes.warnings.empty(),
              "Unknown performanceMode must fall back to smooth with warning.");
    }
    // EnableRendering round-trip & type check
    {
        tintide::AppConfig cfg{};
        cfg.enableRendering = false;
        const std::string json = tintide::SerializeConfigJson(cfg);
        const auto parsed = tintide::ParseConfigJson(json);
        Check(parsed.ok && !parsed.config.enableRendering && !parsed.hasMissingCanonicalFields,
              "enableRendering=false round-trip failed.");
        const auto badType = tintide::ParseConfigJson(R"JSON({"enableRendering": "off"})JSON");
        Check(!badType.ok && !badType.error.empty(), "TypeError: string for enableRendering must fail.");
    }
    // UpdateNotifyMode & LastNotifiedUpdateTag round-trip, fallback & type check
    {
        for (const char* mode : {"off", "once", "every_launch"}) {
            tintide::AppConfig cfg{};
            cfg.updateNotifyMode = mode;
            cfg.lastNotifiedUpdateTag = "v0.3.1";
            const std::string json = tintide::SerializeConfigJson(cfg);
            const auto parsed = tintide::ParseConfigJson(json);
            Check(
                parsed.ok &&
                    parsed.config.updateNotifyMode == mode &&
                    parsed.config.lastNotifiedUpdateTag == "v0.3.1" &&
                    !parsed.hasMissingCanonicalFields,
                "UpdateNotifyMode/lastNotifiedUpdateTag round-trip failed."
            );
        }
        const auto unknownRes = tintide::ParseConfigJson(R"JSON({"updateNotifyMode": "always"})JSON");
        Check(
            unknownRes.ok && unknownRes.config.updateNotifyMode == "once" && !unknownRes.warnings.empty(),
            "Unknown updateNotifyMode must fall back to 'once' with warning."
        );
        const auto badTypeNotify = tintide::ParseConfigJson(R"JSON({"updateNotifyMode": 1})JSON");
        Check(!badTypeNotify.ok && !badTypeNotify.error.empty(), "TypeError: int for updateNotifyMode must fail.");
        const auto badTypeTag = tintide::ParseConfigJson(R"JSON({"lastNotifiedUpdateTag": true})JSON");
        Check(!badTypeTag.ok && !badTypeTag.error.empty(), "TypeError: bool for lastNotifiedUpdateTag must fail.");
    }
}

} // namespace

int main() {
    TestDefaultRoundTrip();
    TestBomPartialAndLegacyPreviewIgnored();
    TestRangeClampingAndWarnings();
    TestMalformedAndTypeErrorsRejected();

    if (gFailures == 0) {
        std::cout << "[PASS] All config_tests passed (4 suites).\n";
        return 0;
    }
    std::cerr << "[FAIL] config_tests failed with " << gFailures << " failure(s).\n";
    return 1;
}
