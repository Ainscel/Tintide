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
    const tintide::ConfigParseResult res = tintide::ParseConfigJson(json);

    Check(res.ok, "RoundTrip: default serialized JSON must parse cleanly: " + res.error);
    Check(res.warnings.empty(), "RoundTrip: default serialized JSON must produce zero warnings.");
    Check(Near(res.config.flowSpeed, defaults.flowSpeed), "RoundTrip: flowSpeed mismatch.");
    Check(Near(res.config.laziness, defaults.laziness), "RoundTrip: laziness mismatch.");
    Check(res.config.enableShoreline == defaults.enableShoreline, "RoundTrip: enableShoreline mismatch.");
    Check(res.config.enableBowWave == defaults.enableBowWave, "RoundTrip: enableBowWave mismatch.");
    Check(res.config.enableTrayClamp == defaults.enableTrayClamp, "RoundTrip: enableTrayClamp mismatch.");
    Check(res.config.colorPreset == defaults.colorPreset, "RoundTrip: colorPreset mismatch.");
    Check(res.config.preview.mode == defaults.preview.mode, "RoundTrip: preview.mode mismatch.");
    Check(res.config.preview.themeMode == defaults.preview.themeMode, "RoundTrip: preview.themeMode mismatch.");
    Check(Near(res.config.preview.dipLeft, defaults.preview.dipLeft), "RoundTrip: preview.dipLeft mismatch.");
    Check(Near(res.config.preview.dipRight, defaults.preview.dipRight), "RoundTrip: preview.dipRight mismatch.");
    Check(Near(res.config.preview.dipDepthPx, defaults.preview.dipDepthPx), "RoundTrip: preview.dipDepthPx mismatch.");
}

void TestBomPartialAndUnknownKeys() {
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
    Check(res.ok, "BomPartial: parse should succeed: " + res.error);
    Check(res.warnings.empty(), "BomPartial: valid partial config with unknown keys should emit no warnings.");
    Check(Near(res.config.flowSpeed, 0.28f), "BomPartial: omitted flowSpeed should keep default 0.28.");
    Check(res.config.colorPreset == "warm", "BomPartial: colorPreset should be 'warm'.");
    Check(!res.config.enableTrayClamp, "BomPartial: enableTrayClamp should be false.");
    Check(res.config.preview.mode == "dip", "BomPartial: preview.mode should be 'dip'.");
    Check(res.config.preview.themeMode == "light", "BomPartial: preview.themeMode should be 'light'.");
    Check(Near(res.config.preview.dipLeft, 0.15f), "BomPartial: dipLeft should be 0.15.");
    Check(Near(res.config.preview.dipRight, 0.55f), "BomPartial: dipRight should be 0.55.");
    Check(Near(res.config.preview.dipDepthPx, 32.5f), "BomPartial: dipDepthPx should be 32.5.");
}

void TestRangeClampingAndWarnings() {
    const std::string outOfRangeJson = R"JSON({
        "flowSpeed": 9.5,
        "laziness": 0.05,
        "colorPreset": "neon",
        "preview": {
            "mode": "bogus",
            "themeMode": "invert",
            "dipLeft": 0.80,
            "dipRight": 0.40,
            "dipDepthPx": -10.0
        }
    })JSON";

    const tintide::ConfigParseResult res = tintide::ParseConfigJson(outOfRangeJson);
    Check(res.ok, "RangeClamp: structurally valid JSON should parse with warnings: " + res.error);
    Check(res.warnings.size() >= 6, "RangeClamp: expected warnings for clamped/unknown values.");
    Check(Near(res.config.flowSpeed, 1.00f), "RangeClamp: flowSpeed should clamp to 1.00.");
    Check(Near(res.config.laziness, 0.40f), "RangeClamp: laziness should clamp to 0.40.");
    Check(res.config.colorPreset == "white", "RangeClamp: unknown colorPreset should fall back to default 'white'.");
    Check(res.config.preview.mode == "max", "RangeClamp: unknown preview.mode should fall back to 'max'.");
    Check(res.config.preview.themeMode == "auto", "RangeClamp: unknown preview.themeMode should fall back to 'auto'.");
    Check(res.config.preview.dipRight >= res.config.preview.dipLeft + 0.019f, "RangeClamp: dipRight must exceed dipLeft.");
    Check(Near(res.config.preview.dipDepthPx, 0.0f), "RangeClamp: negative dipDepthPx should clamp to 0.0.");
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
    // Wrong field type (number instead of bool)
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"enableShoreline": 1})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: number for enableShoreline must fail.");
    }
    // Wrong preview type
    {
        const auto res = tintide::ParseConfigJson(R"JSON({"preview": "max"})JSON");
        Check(!res.ok && !res.error.empty(), "TypeError: string for preview object must fail.");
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
}

} // namespace

int main() {
    TestDefaultRoundTrip();
    TestBomPartialAndUnknownKeys();
    TestRangeClampingAndWarnings();
    TestMalformedAndTypeErrorsRejected();

    if (gFailures == 0) {
        std::cout << "[PASS] All config_tests passed (4 suites).\n";
        return 0;
    }
    std::cerr << "[FAIL] config_tests failed with " << gFailures << " failure(s).\n";
    return 1;
}
