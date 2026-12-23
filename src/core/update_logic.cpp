#include "core/update_logic.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace tintide {

namespace {

constexpr int kMaxJsonDepth = 64;
constexpr std::string_view kDefaultReleasesUrl = "https://github.com/Ainscel/Tintide/releases";

char AsciiLower(char c) noexcept {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) {
            return false;
        }
    }
    return true;
}

bool StartsWithIgnoreCaseAscii(std::string_view text, std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    return EqualsIgnoreCaseAscii(text.substr(0, prefix.size()), prefix);
}

bool EndsWithIgnoreCaseAscii(std::string_view text, std::string_view suffix) noexcept {
    if (text.size() < suffix.size()) {
        return false;
    }
    return EqualsIgnoreCaseAscii(text.substr(text.size() - suffix.size()), suffix);
}

bool IsSafeFilename(std::string_view filename) noexcept {
    if (filename.empty() || filename == "." || filename == "..") {
        return false;
    }
    for (char c : filename) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc >= 0x7Fu) {
            return false;
        }
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            return false;
        }
    }
    if (filename.find("..") != std::string_view::npos) {
        return false;
    }
    return true;
}

bool ParseNonNegativeIntComponent(std::string_view part, int& out) noexcept {
    if (part.empty() || part.size() > 9) {
        return false;
    }
    if (part.size() > 1 && part[0] == '0') {
        return false;
    }
    std::int64_t val = 0;
    for (char c : part) {
        if (c < '0' || c > '9') {
            return false;
        }
        val = val * 10 + (c - '0');
        if (val > std::numeric_limits<int>::max()) {
            return false;
        }
    }
    out = static_cast<int>(val);
    return true;
}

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

    bool TryConsumeNull() noexcept {
        SkipWhitespace();
        return MatchKeyword("null");
    }

    bool ParseString(std::string& out) {
        SkipWhitespace();
        if (AtEnd() || text_[pos_] != '"') {
            SetError("Expected JSON string");
            return false;
        }
        Advance();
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
                        if (codeUnit >= 0xD800u && codeUnit <= 0xDBFFu) {
                            // High surrogate: consume paired low surrogate if present
                            if (pos_ + 6 <= text_.size() && text_[pos_] == '\\' && text_[pos_ + 1] == 'u') {
                                Advance();
                                Advance();
                                std::uint32_t lowUnit = 0;
                                if (!ParseHex4(lowUnit)) {
                                    return false;
                                }
                                if (lowUnit >= 0xDC00u && lowUnit <= 0xDFFFu) {
                                    const std::uint32_t cp =
                                        0x10000u + (((codeUnit - 0xD800u) << 10u) | (lowUnit - 0xDC00u));
                                    AppendUtf8(out, cp);
                                    break;
                                }
                                SetError("Invalid low surrogate in \\uXXXX escape pair");
                                return false;
                            }
                            SetError("Unpaired high surrogate in \\uXXXX escape");
                            return false;
                        }
                        if (codeUnit >= 0xDC00u && codeUnit <= 0xDFFFu) {
                            SetError("Unexpected lone low surrogate in \\uXXXX escape");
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

    bool ParseUint64(std::uint64_t& out) {
        SkipWhitespace();
        if (AtEnd() || text_[pos_] < '0' || text_[pos_] > '9') {
            SetError("Expected non-negative integer");
            return false;
        }
        const std::size_t start = pos_;
        if (text_[pos_] == '0') {
            Advance();
            if (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                SetError("Leading zeros are not allowed in JSON numbers");
                return false;
            }
            out = 0;
        } else {
            std::uint64_t acc = 0;
            while (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                const auto digit = static_cast<std::uint64_t>(text_[pos_] - '0');
                if (acc > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u) {
                    SetError("Integer overflow in JSON number");
                    return false;
                }
                acc = acc * 10u + digit;
                Advance();
            }
            out = acc;
        }
        if (!AtEnd() && (text_[pos_] == '.' || text_[pos_] == 'e' || text_[pos_] == 'E')) {
            SetError("Expected integer, got floating-point JSON number at offset " + std::to_string(start));
            return false;
        }
        return true;
    }

    bool SkipNumber() {
        SkipWhitespace();
        if (!AtEnd() && text_[pos_] == '-') {
            Advance();
        }
        if (AtEnd() || text_[pos_] < '0' || text_[pos_] > '9') {
            SetError("Expected JSON number");
            return false;
        }
        if (text_[pos_] == '0') {
            Advance();
            if (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                SetError("Leading zeros are not allowed in JSON numbers");
                return false;
            }
        } else {
            while (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                Advance();
            }
        }
        if (!AtEnd() && text_[pos_] == '.') {
            Advance();
            if (AtEnd() || text_[pos_] < '0' || text_[pos_] > '9') {
                SetError("Expected digit after decimal point");
                return false;
            }
            while (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                Advance();
            }
        }
        if (!AtEnd() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            Advance();
            if (!AtEnd() && (text_[pos_] == '+' || text_[pos_] == '-')) {
                Advance();
            }
            if (AtEnd() || text_[pos_] < '0' || text_[pos_] > '9') {
                SetError("Expected digit in exponent");
                return false;
            }
            while (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                Advance();
            }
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
        if (c == '-' || (c >= '0' && c <= '9')) {
            return SkipNumber();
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
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | ((cp >> 12u) & 0x0Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | ((cp >> 18u) & 0x07u)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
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

struct RawReleaseAsset {
    std::string name;
    std::string browserDownloadUrl;
    std::string digest;
    std::uint64_t size = 0;
};

bool ParseAssetObject(JsonReader& reader, RawReleaseAsset& out) {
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
        if (!reader.ParseString(key)) {
            return false;
        }
        if (!reader.Consume(':')) {
            return false;
        }

        if (key == "name") {
            if (!reader.TryConsumeNull()) {
                if (!reader.ParseString(out.name)) {
                    return false;
                }
            }
        } else if (key == "browser_download_url") {
            if (!reader.TryConsumeNull()) {
                if (!reader.ParseString(out.browserDownloadUrl)) {
                    return false;
                }
            }
        } else if (key == "digest") {
            if (!reader.TryConsumeNull()) {
                if (!reader.ParseString(out.digest)) {
                    return false;
                }
            }
        } else if (key == "size") {
            if (!reader.TryConsumeNull()) {
                if (!reader.ParseUint64(out.size)) {
                    return false;
                }
            }
        } else {
            if (!reader.SkipValue(2)) {
                return false;
            }
        }

        reader.SkipWhitespace();
        if (!reader.AtEnd() && reader.Peek() == ',') {
            reader.Consume(',');
            continue;
        }
        if (!reader.AtEnd() && reader.Peek() == '}') {
            reader.Consume('}');
            return true;
        }
        reader.SetError("Expected ',' or '}' in asset object");
        return false;
    }
}

bool ParseAssetsArray(JsonReader& reader, std::vector<RawReleaseAsset>& out) {
    if (!reader.Consume('[')) {
        return false;
    }
    reader.SkipWhitespace();
    if (!reader.AtEnd() && reader.Peek() == ']') {
        reader.Consume(']');
        return true;
    }

    while (true) {
        RawReleaseAsset asset{};
        if (!ParseAssetObject(reader, asset)) {
            return false;
        }
        out.push_back(std::move(asset));

        reader.SkipWhitespace();
        if (!reader.AtEnd() && reader.Peek() == ',') {
            reader.Consume(',');
            continue;
        }
        if (!reader.AtEnd() && reader.Peek() == ']') {
            reader.Consume(']');
            return true;
        }
        reader.SetError("Expected ',' or ']' in assets array");
        return false;
    }
}

} // namespace

std::optional<SemVer> ParseStableSemVer(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    if (text[0] == 'v' || text[0] == 'V') {
        text.remove_prefix(1);
    }

    const std::size_t dot1 = text.find('.');
    if (dot1 == std::string_view::npos) {
        return std::nullopt;
    }
    const std::size_t dot2 = text.find('.', dot1 + 1);
    if (dot2 == std::string_view::npos) {
        return std::nullopt;
    }
    if (text.find('.', dot2 + 1) != std::string_view::npos) {
        return std::nullopt;
    }

    SemVer ver{};
    if (!ParseNonNegativeIntComponent(text.substr(0, dot1), ver.major) ||
        !ParseNonNegativeIntComponent(text.substr(dot1 + 1, dot2 - dot1 - 1), ver.minor) ||
        !ParseNonNegativeIntComponent(text.substr(dot2 + 1), ver.patch)) {
        return std::nullopt;
    }
    return ver;
}

std::string FormatSemVer(const SemVer& version) {
    return std::to_string(version.major) + "." +
           std::to_string(version.minor) + "." +
           std::to_string(version.patch);
}

std::string FormatSemVerTag(const SemVer& version) {
    return "v" + FormatSemVer(version);
}

bool IsUpdateAvailable(const SemVer& current, const SemVer& latest) noexcept {
    return latest > current;
}

std::optional<SemVer> ParseInstallerFilenameVersion(std::string_view filename) noexcept {
    if (!IsSafeFilename(filename)) {
        return std::nullopt;
    }
    constexpr std::string_view kPrefix = "Tintide-Setup-v";
    constexpr std::string_view kSuffix = "-win64.exe";
    if (filename.size() <= kPrefix.size() + kSuffix.size()) {
        return std::nullopt;
    }
    if (!StartsWithIgnoreCaseAscii(filename, kPrefix) || !EndsWithIgnoreCaseAscii(filename, kSuffix)) {
        return std::nullopt;
    }
    const std::string_view verPart = filename.substr(
        kPrefix.size(),
        filename.size() - kPrefix.size() - kSuffix.size()
    );
    return ParseStableSemVer(verPart);
}

bool ShouldDeleteCachedUpdateFile(std::string_view filename, const SemVer& currentVersion) noexcept {
    if (!IsSafeFilename(filename)) {
        return false;
    }
    if (EndsWithIgnoreCaseAscii(filename, ".part")) {
        return true;
    }
    const std::optional<SemVer> installerVer = ParseInstallerFilenameVersion(filename);
    if (!installerVer.has_value()) {
        return false;
    }
    return *installerVer <= currentVersion;
}

bool IsAllowedGitHubHttpsUrl(std::string_view url) noexcept {
    constexpr std::string_view kScheme = "https://";
    if (url.size() <= kScheme.size() || url.substr(0, kScheme.size()) != kScheme) {
        return false;
    }
    for (char c : url) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc <= 0x20u || uc >= 0x7Fu) {
            return false;
        }
    }

    const std::string_view rest = url.substr(kScheme.size());
    const std::size_t pathPos = rest.find('/');
    if (pathPos == std::string_view::npos || pathPos == 0) {
        return false;
    }
    const std::string_view authority = rest.substr(0, pathPos);
    if (authority.find('@') != std::string_view::npos ||
        authority.find(':') != std::string_view::npos ||
        authority.find('?') != std::string_view::npos ||
        authority.find('#') != std::string_view::npos) {
        return false;
    }

    return EqualsIgnoreCaseAscii(authority, "api.github.com") ||
           EqualsIgnoreCaseAscii(authority, "github.com") ||
           EqualsIgnoreCaseAscii(authority, "objects.githubusercontent.com") ||
           EqualsIgnoreCaseAscii(authority, "release-assets.githubusercontent.com") ||
           EqualsIgnoreCaseAscii(authority, "github-releases.githubusercontent.com");
}

std::optional<std::string> ParseSha256DigestField(std::string_view digest) noexcept {
    constexpr std::string_view kPrefix = "sha256:";
    constexpr std::size_t kHexLen = 64;
    if (digest.size() != kPrefix.size() + kHexLen) {
        return std::nullopt;
    }
    if (!StartsWithIgnoreCaseAscii(digest, kPrefix)) {
        return std::nullopt;
    }

    std::string hex;
    hex.reserve(kHexLen);
    for (std::size_t i = kPrefix.size(); i < digest.size(); ++i) {
        const char c = digest[i];
        if (c >= '0' && c <= '9') {
            hex.push_back(c);
        } else if (c >= 'a' && c <= 'f') {
            hex.push_back(c);
        } else if (c >= 'A' && c <= 'F') {
            hex.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            return std::nullopt;
        }
    }
    return hex;
}

ReleaseParseResult ParseGitHubLatestReleaseJson(std::string_view jsonText) {
    ReleaseParseResult result{};
    JsonReader reader(jsonText);

    if (!reader.Consume('{')) {
        result.errorCode = ReleaseParseError::InvalidJson;
        result.errorMessage = reader.Error();
        return result;
    }

    std::string tagName;
    std::string htmlUrl;
    bool isDraft = false;
    bool isPrerelease = false;
    std::vector<RawReleaseAsset> assets;

    reader.SkipWhitespace();
    if (!reader.AtEnd() && reader.Peek() == '}') {
        reader.Consume('}');
    } else {
        while (true) {
            std::string key;
            if (!reader.ParseString(key)) {
                result.errorCode = ReleaseParseError::InvalidJson;
                result.errorMessage = reader.Error();
                return result;
            }
            if (!reader.Consume(':')) {
                result.errorCode = ReleaseParseError::InvalidJson;
                result.errorMessage = reader.Error();
                return result;
            }

            if (key == "tag_name") {
                if (!reader.TryConsumeNull()) {
                    if (!reader.ParseString(tagName)) {
                        result.errorCode = ReleaseParseError::InvalidJson;
                        result.errorMessage = reader.Error();
                        return result;
                    }
                }
            } else if (key == "html_url") {
                if (!reader.TryConsumeNull()) {
                    if (!reader.ParseString(htmlUrl)) {
                        result.errorCode = ReleaseParseError::InvalidJson;
                        result.errorMessage = reader.Error();
                        return result;
                    }
                }
            } else if (key == "draft") {
                if (!reader.ParseBool(isDraft)) {
                    result.errorCode = ReleaseParseError::InvalidJson;
                    result.errorMessage = reader.Error();
                    return result;
                }
            } else if (key == "prerelease") {
                if (!reader.ParseBool(isPrerelease)) {
                    result.errorCode = ReleaseParseError::InvalidJson;
                    result.errorMessage = reader.Error();
                    return result;
                }
            } else if (key == "assets") {
                if (!reader.TryConsumeNull()) {
                    if (!ParseAssetsArray(reader, assets)) {
                        result.errorCode = ReleaseParseError::InvalidJson;
                        result.errorMessage = reader.Error();
                        return result;
                    }
                }
            } else {
                if (!reader.SkipValue(1)) {
                    result.errorCode = ReleaseParseError::InvalidJson;
                    result.errorMessage = reader.Error();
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
            reader.SetError("Expected ',' or '}' in release JSON root");
            result.errorCode = ReleaseParseError::InvalidJson;
            result.errorMessage = reader.Error();
            return result;
        }
    }

    reader.SkipWhitespace();
    if (!reader.AtEnd()) {
        reader.SetError("Unexpected trailing tokens after release JSON object");
        result.errorCode = ReleaseParseError::InvalidJson;
        result.errorMessage = reader.Error();
        return result;
    }

    if (isDraft || isPrerelease) {
        result.errorCode = ReleaseParseError::IsDraftOrPrerelease;
        result.errorMessage = "Release is marked as draft or prerelease.";
        return result;
    }

    const std::optional<SemVer> tagVersion = ParseStableSemVer(tagName);
    if (!tagVersion.has_value()) {
        result.errorCode = ReleaseParseError::InvalidTagVersion;
        result.errorMessage = "Invalid or non-stable release tag_name: '" + tagName + "'.";
        return result;
    }

    const RawReleaseAsset* matchedAsset = nullptr;
    for (const RawReleaseAsset& asset : assets) {
        if (!IsSafeFilename(asset.name) &&
            asset.name.find("Tintide-Setup") != std::string::npos) {
            result.errorCode = ReleaseParseError::InvalidAssetName;
            result.errorMessage = "Unsafe installer asset filename: '" + asset.name + "'.";
            return result;
        }
        const std::optional<SemVer> assetVer = ParseInstallerFilenameVersion(asset.name);
        if (assetVer.has_value() && *assetVer == *tagVersion) {
            matchedAsset = &asset;
            break;
        }
    }

    if (matchedAsset == nullptr) {
        result.errorCode = ReleaseParseError::MissingInstallerAsset;
        result.errorMessage = "No matching Tintide-Setup-v" + FormatSemVer(*tagVersion) + "-win64.exe asset found.";
        return result;
    }

    const std::optional<std::string> sha256Hex = ParseSha256DigestField(matchedAsset->digest);
    if (!sha256Hex.has_value()) {
        result.errorCode = ReleaseParseError::MissingOrInvalidDigest;
        result.errorMessage = "Installer asset is missing a valid GitHub sha256 digest.";
        return result;
    }

    if (!IsAllowedGitHubHttpsUrl(matchedAsset->browserDownloadUrl)) {
        result.errorCode = ReleaseParseError::InvalidDownloadUrl;
        result.errorMessage = "Installer download URL is not an allowed GitHub HTTPS origin.";
        return result;
    }

    result.ok = true;
    result.errorCode = ReleaseParseError::None;
    result.release.version = *tagVersion;
    result.release.tagName = FormatSemVerTag(*tagVersion);
    result.release.releasePageUrl = IsAllowedGitHubHttpsUrl(htmlUrl)
        ? htmlUrl
        : std::string(kDefaultReleasesUrl);
    result.release.assetName = matchedAsset->name;
    result.release.downloadUrl = matchedAsset->browserDownloadUrl;
    result.release.expectedSha256Hex = *sha256Hex;
    result.release.sizeBytes = matchedAsset->size;
    return result;
}

bool ShouldShowUpdateNotification(
    std::string_view notifyMode,
    bool hasAvailableUpdate,
    std::string_view availableTag,
    std::string_view lastNotifiedTag,
    bool notifiedThisLaunch
) noexcept {
    if (!hasAvailableUpdate || availableTag.empty()) {
        return false;
    }
    if (notifyMode == "once") {
        return availableTag != lastNotifiedTag;
    }
    if (notifyMode == "every_launch") {
        return !notifiedThisLaunch;
    }
    return false;
}

} // namespace tintide
