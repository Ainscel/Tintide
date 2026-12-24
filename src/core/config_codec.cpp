#include "core/config_codec.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <string>

namespace tintide {

namespace {

constexpr int kMaxJsonDepth = 32;

class JsonReader {
public:
    explicit JsonReader(std::string_view text) noexcept : text_(text) {
        // Skip optional UTF-8 BOM
        if (text_.size() >= 3 &&
            static_cast<unsigned char>(text_[0]) == 0xEF &&
            static_cast<unsigned char>(text_[1]) == 0xBB &&
            static_cast<unsigned char>(text_[2]) == 0xBF) {
            pos_ = 3;
        }
    }

    void SkipWhitespace() noexcept {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                Advance();
            } else {
                break;
            }
        }
    }

    [[nodiscard]] bool AtEnd() const noexcept { return pos_ >= text_.size(); }
    [[nodiscard]] char Peek() const noexcept { return pos_ < text_.size() ? text_[pos_] : '\0'; }

    bool Consume(char expected) {
        SkipWhitespace();
        if (AtEnd() || text_[pos_] != expected) {
            SetError(std::string("Expected '") + expected + "'");
            return false;
        }
        Advance();
        return true;
    }

    bool ParseString(std::string& out) {
        SkipWhitespace();
        if (AtEnd() || text_[pos_] != '"') {
            SetError("Expected JSON string");
            return false;
        }
        Advance(); // '"'
        out.clear();

        while (!AtEnd()) {
            const char c = text_[pos_];
            if (c == '"') {
                Advance();
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20u) {
                SetError("Unescaped control character in string");
                return false;
            }
            if (c == '\\') {
                Advance();
                if (AtEnd()) {
                    SetError("Unterminated escape sequence in string");
                    return false;
                }
                const char esc = text_[pos_];
                Advance();
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        std::uint32_t codeUnit = 0;
                        if (!ParseHex4(codeUnit)) {
                            return false;
                        }
                        AppendUtf8(out, codeUnit);
                        break;
                    }
                    default:
                        SetError(std::string("Invalid escape sequence '\\") + esc + "'");
                        return false;
                }
            } else {
                out.push_back(c);
                Advance();
            }
        }
        SetError("Unterminated string literal");
        return false;
    }

    bool ParseBool(bool& out) {
        SkipWhitespace();
        if (MatchKeyword("true")) {
            out = true;
            return true;
        }
        if (MatchKeyword("false")) {
            out = false;
            return true;
        }
        SetError("Expected boolean (true or false)");
        return false;
    }

    bool ParseNumber(float& out) {
        SkipWhitespace();
        const std::size_t start = pos_;
        if (!AtEnd() && text_[pos_] == '-') {
            Advance();
        }
        if (AtEnd() || !std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
            SetError("Expected JSON number");
            return false;
        }
        if (text_[pos_] == '0') {
            Advance();
            if (!AtEnd() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                SetError("Leading zeros are not allowed in JSON numbers");
                return false;
            }
        } else {
            while (!AtEnd() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                Advance();
            }
        }
        if (!AtEnd() && text_[pos_] == '.') {
            Advance();
            if (AtEnd() || !std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                SetError("Expected digit after decimal point");
                return false;
            }
            while (!AtEnd() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                Advance();
            }
        }
        if (!AtEnd() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            Advance();
            if (!AtEnd() && (text_[pos_] == '+' || text_[pos_] == '-')) {
                Advance();
            }
            if (AtEnd() || !std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                SetError("Expected digit in exponent");
                return false;
            }
            while (!AtEnd() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                Advance();
            }
        }

        const std::string token(text_.substr(start, pos_ - start));
        char* endPtr = nullptr;
        const double val = std::strtod(token.c_str(), &endPtr);
        if (endPtr == nullptr || *endPtr != '\0' || !std::isfinite(val)) {
            SetError("Number out of finite range: " + token);
            return false;
        }
        out = static_cast<float>(val);
        if (!std::isfinite(out)) {
            SetError("Number out of float range: " + token);
            return false;
        }
        return true;
    }

    bool SkipValue(int depth = 0) {
        if (depth > kMaxJsonDepth) {
            SetError("JSON nesting depth exceeded");
            return false;
        }
        SkipWhitespace();
        if (AtEnd()) {
            SetError("Unexpected end of input while expecting a value");
            return false;
        }
        const char c = Peek();
        if (c == '"') {
            std::string dummy;
            return ParseString(dummy);
        }
        if (c == '{') {
            Advance();
            SkipWhitespace();
            if (!AtEnd() && Peek() == '}') {
                Advance();
                return true;
            }
            while (true) {
                std::string key;
                if (!ParseString(key)) return false;
                if (!Consume(':')) return false;
                if (!SkipValue(depth + 1)) return false;
                SkipWhitespace();
                if (!AtEnd() && Peek() == ',') {
                    Advance();
                    continue;
                }
                if (!AtEnd() && Peek() == '}') {
                    Advance();
                    return true;
                }
                SetError("Expected ',' or '}' in object");
                return false;
            }
        }
        if (c == '[') {
            Advance();
            SkipWhitespace();
            if (!AtEnd() && Peek() == ']') {
                Advance();
                return true;
            }
            while (true) {
                if (!SkipValue(depth + 1)) return false;
                SkipWhitespace();
                if (!AtEnd() && Peek() == ',') {
                    Advance();
                    continue;
                }
                if (!AtEnd() && Peek() == ']') {
                    Advance();
                    return true;
                }
                SetError("Expected ',' or ']' in array");
                return false;
            }
        }
        if (c == 't' || c == 'f') {
            bool b = false;
            return ParseBool(b);
        }
        if (c == 'n') {
            if (MatchKeyword("null")) {
                return true;
            }
            SetError("Invalid literal");
            return false;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            float num = 0.0f;
            return ParseNumber(num);
        }
        SetError(std::string("Unexpected character '") + c + "'");
        return false;
    }

    void SetError(std::string_view msg) {
        if (error_.empty()) {
            std::ostringstream oss;
            oss << "JSON error at line " << line_ << ", col " << col_ << ": " << msg;
            error_ = oss.str();
        }
    }

    [[nodiscard]] const std::string& Error() const noexcept { return error_; }

private:
    void Advance() noexcept {
        if (pos_ < text_.size()) {
            if (text_[pos_] == '\n') {
                ++line_;
                col_ = 1;
            } else {
                ++col_;
            }
            ++pos_;
        }
    }

    bool MatchKeyword(std::string_view kw) noexcept {
        if (text_.size() - pos_ < kw.size()) {
            return false;
        }
        if (text_.substr(pos_, kw.size()) != kw) {
            return false;
        }
        for (std::size_t i = 0; i < kw.size(); ++i) {
            Advance();
        }
        return true;
    }

    bool ParseHex4(std::uint32_t& out) {
        out = 0;
        for (int i = 0; i < 4; ++i) {
            if (AtEnd()) {
                SetError("Incomplete \\uXXXX escape");
                return false;
            }
            const char h = text_[pos_];
            Advance();
            out <<= 4u;
            if (h >= '0' && h <= '9') {
                out |= static_cast<std::uint32_t>(h - '0');
            } else if (h >= 'a' && h <= 'f') {
                out |= static_cast<std::uint32_t>(10 + (h - 'a'));
            } else if (h >= 'A' && h <= 'F') {
                out |= static_cast<std::uint32_t>(10 + (h - 'A'));
            } else {
                SetError("Invalid hex digit in \\uXXXX escape");
                return false;
            }
        }
        return true;
    }

    static void AppendUtf8(std::string& out, std::uint32_t cp) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | ((cp >> 6u) & 0x1Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xE0u | ((cp >> 12u) & 0x0Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    std::string_view text_;
    std::size_t pos_ = 0;
    std::size_t line_ = 1;
    std::size_t col_ = 1;
    std::string error_;
};

float ClampWithWarning(
    float value,
    float minVal,
    float maxVal,
    std::string_view fieldName,
    std::vector<std::string>& warnings
) {
    if (value < minVal || value > maxVal) {
        const float clamped = std::clamp(value, minVal, maxVal);
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2)
            << "Field '" << fieldName << "' value " << value
            << " out of range [" << minVal << ", " << maxVal << "], clamped to " << clamped << ".";
        warnings.push_back(oss.str());
        return clamped;
    }
    return value;
}

int ClampIntWithWarning(
    float rawValue,
    int minVal,
    int maxVal,
    std::string_view fieldName,
    std::vector<std::string>& warnings
) {
    const int rounded = static_cast<int>(std::lround(rawValue));
    if (rounded < minVal || rounded > maxVal) {
        const int clamped = std::clamp(rounded, minVal, maxVal);
        std::ostringstream oss;
        oss << "Field '" << fieldName << "' value " << rounded
            << " out of range [" << minVal << ", " << maxVal << "], clamped to " << clamped << ".";
        warnings.push_back(oss.str());
        return clamped;
    }
    return rounded;
}

std::string EscapeJsonString(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 2);
    out.push_back('"');
    for (char c : input) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    out.push_back('"');
    return out;
}

} // namespace

ConfigParseResult ParseConfigJson(std::string_view jsonText) {
    ConfigParseResult result{};
    JsonReader reader(jsonText);

    if (!reader.Consume('{')) {
        result.error = reader.Error();
        return result;
    }

    bool seenFlowSpeed = false;
    bool seenLaziness = false;
    bool seenTideSlopeWidth = false;
    bool seenWindowColorPercent = false;
    bool seenStreamSharpness = false;
    bool seenEnableShoreline = false;
    bool seenShorelineMinPx = false;
    bool seenShorelineMaxPx = false;
    bool seenEnableSnapTide = false;
    bool seenEnableWindowDipTide = false;
    bool seenWindowDipTriggerMode = false;
    bool seenEnableBowWave = false;
    bool seenTrayReadabilityMode = false;
    bool seenColorMode = false;
    bool seenWallpaperSampleMode = false;
    bool seenWindowSampleMode = false;
    bool seenWindowBorderStartPx = false;
    bool seenColorDebounceLevel = false;
    bool seenColorPreset = false;
    bool seenWallpaperColorPreset = false;
    bool seenSubmergedFullDepth = false;
    bool seenWindowPigmentStartTide = false;
    bool seenSlopeFlowFollow = false;
    bool seenEnableRendering = false;
    bool seenPerformanceMode = false;
    bool seenAutoCheckUpdate = false;
    bool seenUpdateNotifyMode = false;
    bool seenLastNotifiedUpdateTag = false;
    bool seenEnableVerboseLogs = false;

    reader.SkipWhitespace();
    if (!reader.AtEnd() && reader.Peek() == '}') {
        reader.Consume('}');
    } else {
        while (true) {
            std::string key;
            if (!reader.ParseString(key)) {
                result.error = reader.Error();
                return result;
            }
            if (!reader.Consume(':')) {
                result.error = reader.Error();
                return result;
            }

            if (key == "flowSpeed") {
                seenFlowSpeed = true;
                float val = 0.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.flowSpeed = ClampWithWarning(val, 0.10f, 1.00f, "flowSpeed", result.warnings);
            } else if (key == "laziness") {
                seenLaziness = true;
                float val = 0.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.laziness = ClampWithWarning(val, 0.40f, 1.60f, "laziness", result.warnings);
            } else if (key == "tideSlopeWidth") {
                seenTideSlopeWidth = true;
                float val = 1.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.tideSlopeWidth = ClampWithWarning(val, 0.30f, 5.00f, "tideSlopeWidth", result.warnings);
            } else if (key == "windowColorPercent") {
                seenWindowColorPercent = true;
                float val = 40.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.windowColorPercent = ClampIntWithWarning(val, 10, 75, "windowColorPercent", result.warnings);
            } else if (key == "streamSharpness") {
                seenStreamSharpness = true;
                float val = 0.50f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.streamSharpness = ClampWithWarning(val, 0.00f, 1.00f, "streamSharpness", result.warnings);
            } else if (key == "enableShoreline") {
                seenEnableShoreline = true;
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableShoreline = val;
            } else if (key == "shorelineMinPx") {
                seenShorelineMinPx = true;
                float val = 0.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.shorelineMinPx = ClampIntWithWarning(val, 0, 20, "shorelineMinPx", result.warnings);
            } else if (key == "shorelineMaxPx") {
                seenShorelineMaxPx = true;
                float val = 5.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.shorelineMaxPx = ClampIntWithWarning(val, 0, 20, "shorelineMaxPx", result.warnings);
            } else if (key == "enableSnapTide") {
                seenEnableSnapTide = true;
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableSnapTide = val;
            } else if (key == "enableWindowDipTide") {
                seenEnableWindowDipTide = true;
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableWindowDipTide = val;
            } else if (key == "windowDipTriggerMode") {
                seenWindowDipTriggerMode = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "top" || val == "bottom") {
                    result.config.windowDipTriggerMode = val;
                } else {
                    result.warnings.push_back(
                        "Unknown windowDipTriggerMode '" + val + "', falling back to '" +
                        result.config.windowDipTriggerMode + "'."
                    );
                }
            } else if (key == "enableBowWave") {
                seenEnableBowWave = true;
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableBowWave = val;
            } else if (key == "trayReadabilityMode") {
                seenTrayReadabilityMode = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "off" || val == "shadow" || val == "fluid") {
                    result.config.trayReadabilityMode = val;
                } else {
                    result.warnings.push_back(
                        "Unknown trayReadabilityMode '" + val + "', falling back to '" +
                        result.config.trayReadabilityMode + "'."
                    );
                }
            } else if (key == "enableTrayClamp") {
                // Legacy v0.1/v0.2 boolean field migration (auto-upgraded to trayReadabilityMode on save)
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (!seenTrayReadabilityMode) {
                    result.config.trayReadabilityMode = val ? "shadow" : "off";
                }
            } else if (key == "colorMode") {
                seenColorMode = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "live" || val == "preset") {
                    result.config.colorMode = val;
                } else {
                    result.warnings.push_back(
                        "Unknown colorMode '" + val + "', falling back to '" + result.config.colorMode + "'."
                    );
                }
            } else if (key == "wallpaperSampleMode") {
                seenWallpaperSampleMode = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "taskbar" || val == "whole" || val == "focal") {
                    result.config.wallpaperSampleMode = val;
                } else {
                    result.warnings.push_back(
                        "Unknown wallpaperSampleMode '" + val + "', falling back to '" + result.config.wallpaperSampleMode + "'."
                    );
                }
            } else if (key == "wallpaperSampleAboveTaskbar") {
                // Legacy v1.2 boolean field: accept silently and migrate to canonical wallpaperSampleMode on rewrite.
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (!seenWallpaperSampleMode) {
                    result.config.wallpaperSampleMode = "taskbar";
                }
            } else if (key == "windowSampleMode") {
                seenWindowSampleMode = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "hybrid" || val == "edge") {
                    result.config.windowSampleMode = val;
                } else {
                    result.warnings.push_back(
                        "Unknown windowSampleMode '" + val + "', falling back to '" + result.config.windowSampleMode + "'."
                    );
                }
            } else if (key == "windowBorderStartPx") {
                seenWindowBorderStartPx = true;
                float val = 1.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.windowBorderStartPx = ClampIntWithWarning(val, 0, 1, "windowBorderStartPx", result.warnings);
            } else if (key == "colorDebounceLevel") {
                seenColorDebounceLevel = true;
                float val = 4.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.colorDebounceLevel = ClampIntWithWarning(val, 0, 10, "colorDebounceLevel", result.warnings);
            } else if (key == "colorPreset") {
                seenColorPreset = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "white" || val == "warm" || val == "dark" || val == "mint") {
                    result.config.colorPreset = val;
                } else {
                    result.warnings.push_back(
                        "Unknown colorPreset '" + val + "', falling back to '" + result.config.colorPreset + "'."
                    );
                }
            } else if (key == "wallpaperColorPreset") {
                seenWallpaperColorPreset = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "blue" || val == "warm" || val == "dark" || val == "mint") {
                    result.config.wallpaperColorPreset = val;
                } else {
                    result.warnings.push_back(
                        "Unknown wallpaperColorPreset '" + val + "', falling back to '" +
                        result.config.wallpaperColorPreset + "'."
                    );
                }
            } else if (key == "submergedFullDepth") {
                seenSubmergedFullDepth = true;
                float val = 1.00f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.submergedFullDepth = ClampWithWarning(val, 0.50f, 1.50f, "submergedFullDepth", result.warnings);
            } else if (key == "windowPigmentStartTide") {
                seenWindowPigmentStartTide = true;
                float val = 0.45f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.windowPigmentStartTide = ClampWithWarning(val, 0.20f, 0.70f, "windowPigmentStartTide", result.warnings);
            } else if (key == "slopeFlowFollow") {
                seenSlopeFlowFollow = true;
                float val = 0.96f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.slopeFlowFollow = ClampWithWarning(val, 0.20f, 1.00f, "slopeFlowFollow", result.warnings);
            } else if (key == "enableRendering") {
                seenEnableRendering = true;
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableRendering = val;
            } else if (key == "performanceMode") {
                seenPerformanceMode = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "smooth" || val == "eco" || val == "ultra_eco") {
                    result.config.performanceMode = val;
                } else {
                    result.warnings.push_back(
                        "Unknown performanceMode '" + val + "', falling back to '" +
                        result.config.performanceMode + "'."
                    );
                }
            } else if (key == "autoCheckUpdate") {
                seenAutoCheckUpdate = true;
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.autoCheckUpdate = val;
            } else if (key == "updateNotifyMode") {
                seenUpdateNotifyMode = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                if (val == "off" || val == "once" || val == "every_launch") {
                    result.config.updateNotifyMode = val;
                } else {
                    result.warnings.push_back(
                        "Unknown updateNotifyMode '" + val + "', falling back to '" +
                        result.config.updateNotifyMode + "'."
                    );
                }
            } else if (key == "lastNotifiedUpdateTag") {
                seenLastNotifiedUpdateTag = true;
                std::string val;
                if (!reader.ParseString(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.lastNotifiedUpdateTag = val;
            } else if (key == "enableVerboseLogs") {
                seenEnableVerboseLogs = true;
                bool val = false;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableVerboseLogs = val;
            } else {
                // Unknown keys (including legacy Step 1B "preview" objects) are skipped silently.
                if (!reader.SkipValue(1)) {
                    result.error = reader.Error();
                    return result;
                }
            }

            reader.SkipWhitespace();
            if (!reader.AtEnd() && reader.Peek() == ',') {
                reader.Consume(',');
                continue;
            }
            if (!reader.AtEnd() && reader.Peek() == '}') {
                reader.Consume('}');
                break;
            }
            reader.SetError("Expected ',' or '}' in root object");
            result.error = reader.Error();
            return result;
        }
    }

    reader.SkipWhitespace();
    if (!reader.AtEnd()) {
        reader.SetError("Unexpected trailing tokens after root JSON object");
        result.error = reader.Error();
        return result;
    }

    if (result.config.shorelineMinPx > result.config.shorelineMaxPx) {
        if (seenShorelineMinPx && !seenShorelineMaxPx) {
            std::ostringstream oss;
            oss << "Field 'shorelineMinPx' (" << result.config.shorelineMinPx
                << ") exceeds default 'shorelineMaxPx' (" << result.config.shorelineMaxPx
                << "); raised 'shorelineMaxPx' to " << result.config.shorelineMinPx << ".";
            result.warnings.push_back(oss.str());
            result.config.shorelineMaxPx = result.config.shorelineMinPx;
        } else {
            std::ostringstream oss;
            oss << "Field 'shorelineMinPx' (" << result.config.shorelineMinPx
                << ") exceeds 'shorelineMaxPx' (" << result.config.shorelineMaxPx
                << "); clamped 'shorelineMinPx' to " << result.config.shorelineMaxPx << ".";
            result.warnings.push_back(oss.str());
            result.config.shorelineMinPx = result.config.shorelineMaxPx;
        }
    }

    result.hasMissingCanonicalFields = !(
        seenFlowSpeed &&
        seenLaziness &&
        seenTideSlopeWidth &&
        seenWindowColorPercent &&
        seenStreamSharpness &&
        seenEnableShoreline &&
        seenShorelineMinPx &&
        seenShorelineMaxPx &&
        seenEnableSnapTide &&
        seenEnableWindowDipTide &&
        seenWindowDipTriggerMode &&
        seenEnableBowWave &&
        seenTrayReadabilityMode &&
        seenColorMode &&
        seenWallpaperSampleMode &&
        seenWindowSampleMode &&
        seenWindowBorderStartPx &&
        seenColorDebounceLevel &&
        seenColorPreset &&
        seenWallpaperColorPreset &&
        seenSubmergedFullDepth &&
        seenWindowPigmentStartTide &&
        seenSlopeFlowFollow &&
        seenEnableRendering &&
        seenPerformanceMode &&
        seenAutoCheckUpdate &&
        seenUpdateNotifyMode &&
        seenLastNotifiedUpdateTag &&
        seenEnableVerboseLogs
    );
    result.ok = true;
    return result;
}

std::string SerializeConfigJson(const AppConfig& config) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "{\n";
    oss << "  \"flowSpeed\": " << config.flowSpeed << ",\n";
    oss << "  \"laziness\": " << config.laziness << ",\n";
    oss << "  \"tideSlopeWidth\": " << config.tideSlopeWidth << ",\n";
    oss << "  \"windowColorPercent\": " << config.windowColorPercent << ",\n";
    oss << "  \"streamSharpness\": " << config.streamSharpness << ",\n";
    oss << "  \"enableShoreline\": " << (config.enableShoreline ? "true" : "false") << ",\n";
    oss << "  \"shorelineMinPx\": " << config.shorelineMinPx << ",\n";
    oss << "  \"shorelineMaxPx\": " << config.shorelineMaxPx << ",\n";
    oss << "  \"enableSnapTide\": " << (config.enableSnapTide ? "true" : "false") << ",\n";
    oss << "  \"enableWindowDipTide\": " << (config.enableWindowDipTide ? "true" : "false") << ",\n";
    oss << "  \"windowDipTriggerMode\": " << EscapeJsonString(config.windowDipTriggerMode) << ",\n";
    oss << "  \"enableBowWave\": " << (config.enableBowWave ? "true" : "false") << ",\n";
    oss << "  \"trayReadabilityMode\": " << EscapeJsonString(config.trayReadabilityMode) << ",\n";
    oss << "  \"colorMode\": " << EscapeJsonString(config.colorMode) << ",\n";
    oss << "  \"wallpaperSampleMode\": " << EscapeJsonString(config.wallpaperSampleMode) << ",\n";
    oss << "  \"windowSampleMode\": " << EscapeJsonString(config.windowSampleMode) << ",\n";
    oss << "  \"windowBorderStartPx\": " << config.windowBorderStartPx << ",\n";
    oss << "  \"colorDebounceLevel\": " << config.colorDebounceLevel << ",\n";
    oss << "  \"colorPreset\": " << EscapeJsonString(config.colorPreset) << ",\n";
    oss << "  \"wallpaperColorPreset\": " << EscapeJsonString(config.wallpaperColorPreset) << ",\n";
    oss << "  \"submergedFullDepth\": " << config.submergedFullDepth << ",\n";
    oss << "  \"windowPigmentStartTide\": " << config.windowPigmentStartTide << ",\n";
    oss << "  \"slopeFlowFollow\": " << config.slopeFlowFollow << ",\n";
    oss << "  \"enableRendering\": " << (config.enableRendering ? "true" : "false") << ",\n";
    oss << "  \"performanceMode\": " << EscapeJsonString(config.performanceMode) << ",\n";
    oss << "  \"autoCheckUpdate\": " << (config.autoCheckUpdate ? "true" : "false") << ",\n";
    oss << "  \"updateNotifyMode\": " << EscapeJsonString(config.updateNotifyMode) << ",\n";
    oss << "  \"lastNotifiedUpdateTag\": " << EscapeJsonString(config.lastNotifiedUpdateTag) << ",\n";
    oss << "  \"enableVerboseLogs\": " << (config.enableVerboseLogs ? "true" : "false") << "\n";
    oss << "}\n";
    return oss.str();
}

} // namespace tintide
