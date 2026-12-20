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

bool ParsePreviewObject(JsonReader& reader, PreviewConfig& preview, std::vector<std::string>& warnings) {
    if (!reader.Consume('{')) {
        return false;
    }
    reader.SkipWhitespace();
    if (!reader.AtEnd() && reader.Peek() == '}') {
        reader.Consume('}');
        return true;
    }

    while (true) {
        std::string key;
        if (!reader.ParseString(key)) return false;
        if (!reader.Consume(':')) return false;

        if (key == "mode") {
            std::string val;
            if (!reader.ParseString(val)) return false;
            if (val == "desktop" || val == "max" || val == "dip") {
                preview.mode = val;
            } else {
                warnings.push_back("Unknown preview.mode '" + val + "', using '" + preview.mode + "'.");
            }
        } else if (key == "themeMode") {
            std::string val;
            if (!reader.ParseString(val)) return false;
            if (val == "auto" || val == "dark" || val == "light") {
                preview.themeMode = val;
            } else {
                warnings.push_back("Unknown preview.themeMode '" + val + "', using '" + preview.themeMode + "'.");
            }
        } else if (key == "dipLeft") {
            float val = 0.0f;
            if (!reader.ParseNumber(val)) return false;
            preview.dipLeft = ClampWithWarning(val, 0.0f, 0.98f, "preview.dipLeft", warnings);
        } else if (key == "dipRight") {
            float val = 0.0f;
            if (!reader.ParseNumber(val)) return false;
            preview.dipRight = ClampWithWarning(val, 0.02f, 1.0f, "preview.dipRight", warnings);
        } else if (key == "dipDepthPx") {
            float val = 0.0f;
            if (!reader.ParseNumber(val)) return false;
            preview.dipDepthPx = ClampWithWarning(val, 0.0f, 200.0f, "preview.dipDepthPx", warnings);
        } else {
            if (!reader.SkipValue(1)) return false;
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
        reader.SetError("Expected ',' or '}' in preview object");
        return false;
    }

    if (preview.dipRight < preview.dipLeft + 0.02f) {
        const float fixedRight = std::min(1.0f, preview.dipLeft + 0.02f);
        const float fixedLeft = std::max(0.0f, fixedRight - 0.02f);
        warnings.push_back("preview.dipRight must be greater than preview.dipLeft; adjusted to valid span.");
        preview.dipLeft = fixedLeft;
        preview.dipRight = fixedRight;
    }

    return true;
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
                float val = 0.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.flowSpeed = ClampWithWarning(val, 0.10f, 1.00f, "flowSpeed", result.warnings);
            } else if (key == "laziness") {
                float val = 0.0f;
                if (!reader.ParseNumber(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.laziness = ClampWithWarning(val, 0.40f, 1.60f, "laziness", result.warnings);
            } else if (key == "enableShoreline") {
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableShoreline = val;
            } else if (key == "enableBowWave") {
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableBowWave = val;
            } else if (key == "enableTrayClamp") {
                bool val = true;
                if (!reader.ParseBool(val)) {
                    result.error = reader.Error();
                    return result;
                }
                result.config.enableTrayClamp = val;
            } else if (key == "colorPreset") {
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
            } else if (key == "preview") {
                if (!ParsePreviewObject(reader, result.config.preview, result.warnings)) {
                    result.error = reader.Error();
                    return result;
                }
            } else {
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

    result.ok = true;
    return result;
}

std::string SerializeConfigJson(const AppConfig& config) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "{\n";
    oss << "  \"flowSpeed\": " << config.flowSpeed << ",\n";
    oss << "  \"laziness\": " << config.laziness << ",\n";
    oss << "  \"enableShoreline\": " << (config.enableShoreline ? "true" : "false") << ",\n";
    oss << "  \"enableBowWave\": " << (config.enableBowWave ? "true" : "false") << ",\n";
    oss << "  \"enableTrayClamp\": " << (config.enableTrayClamp ? "true" : "false") << ",\n";
    oss << "  \"colorPreset\": " << EscapeJsonString(config.colorPreset) << ",\n";
    oss << "  \"preview\": {\n";
    oss << "    \"mode\": " << EscapeJsonString(config.preview.mode) << ",\n";
    oss << "    \"themeMode\": " << EscapeJsonString(config.preview.themeMode) << ",\n";
    oss << "    \"dipLeft\": " << config.preview.dipLeft << ",\n";
    oss << "    \"dipRight\": " << config.preview.dipRight << ",\n";
    oss << "    \"dipDepthPx\": " << std::setprecision(1) << config.preview.dipDepthPx << "\n";
    oss << "  }\n";
    oss << "}\n";
    return oss.str();
}

} // namespace tintide
