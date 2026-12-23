#include "core/update_logic.hpp"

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

void TestSemVerParsingAndComparison() {
    const auto v010 = tintide::ParseStableSemVer("0.1.0");
    const auto v020 = tintide::ParseStableSemVer("v0.2.0");
    const auto v100 = tintide::ParseStableSemVer("V1.0.0");
    const auto v0100 = tintide::ParseStableSemVer("0.10.0");

    Check(v010.has_value() && v010->major == 0 && v010->minor == 1 && v010->patch == 0, "SemVer: 0.1.0 should parse.");
    Check(v020.has_value() && v020->major == 0 && v020->minor == 2 && v020->patch == 0, "SemVer: v0.2.0 should parse.");
    Check(v100.has_value() && v100->major == 1 && v100->minor == 0 && v100->patch == 0, "SemVer: V1.0.0 should parse.");
    Check(v0100.has_value() && v0100->minor == 10, "SemVer: 0.10.0 should parse.");

    Check(tintide::IsUpdateAvailable(*v010, *v020), "SemVer: 0.2.0 > 0.1.0.");
    Check(tintide::IsUpdateAvailable(*v020, *v0100), "SemVer: 0.10.0 > 0.2.0.");
    Check(!tintide::IsUpdateAvailable(*v020, *v020), "SemVer: 0.2.0 == 0.2.0 is not an update.");
    Check(!tintide::IsUpdateAvailable(*v100, *v020), "SemVer: 0.2.0 < 1.0.0 is not an update.");

    Check(tintide::FormatSemVer(*v020) == "0.2.0", "SemVer: FormatSemVer mismatch.");
    Check(tintide::FormatSemVerTag(*v020) == "v0.2.0", "SemVer: FormatSemVerTag mismatch.");

    // Rejected formats
    Check(!tintide::ParseStableSemVer("").has_value(), "SemVer: empty must fail.");
    Check(!tintide::ParseStableSemVer("v0.2.0-beta.1").has_value(), "SemVer: prerelease must fail.");
    Check(!tintide::ParseStableSemVer("v0.2.0+build123").has_value(), "SemVer: build metadata must fail.");
    Check(!tintide::ParseStableSemVer("0.2").has_value(), "SemVer: 2-part version must fail.");
    Check(!tintide::ParseStableSemVer("0.2.0.1").has_value(), "SemVer: 4-part version must fail.");
    Check(!tintide::ParseStableSemVer("0.02.0").has_value(), "SemVer: leading zero component must fail.");
    Check(!tintide::ParseStableSemVer("-1.0.0").has_value(), "SemVer: negative component must fail.");
}

void TestInstallerFilenameAndCachePolicy() {
    const auto parsed = tintide::ParseInstallerFilenameVersion("Tintide-Setup-v0.2.0-win64.exe");
    Check(parsed.has_value() && *parsed == (tintide::SemVer{0, 2, 0}), "Filename: valid setup exe must parse.");

    // Path traversal & invalid filenames must be rejected
    Check(!tintide::ParseInstallerFilenameVersion("../Tintide-Setup-v0.2.0-win64.exe").has_value(), "Filename: traversal must fail.");
    Check(!tintide::ParseInstallerFilenameVersion("dir\\Tintide-Setup-v0.2.0-win64.exe").has_value(), "Filename: backslash must fail.");
    Check(!tintide::ParseInstallerFilenameVersion("Tintide-Setup-v0.2.0-rc1-win64.exe").has_value(), "Filename: prerelease must fail.");
    Check(!tintide::ParseInstallerFilenameVersion("Tintide-v0.2.0-win64.zip").has_value(), "Filename: zip must fail.");

    const tintide::SemVer current{0, 2, 0};
    Check(tintide::ShouldDeleteCachedUpdateFile("Tintide-Setup-v0.1.0-win64.exe", current), "Cache: older installer should be deleted.");
    Check(tintide::ShouldDeleteCachedUpdateFile("Tintide-Setup-v0.2.0-win64.exe", current), "Cache: current version installer should be deleted.");
    Check(!tintide::ShouldDeleteCachedUpdateFile("Tintide-Setup-v0.3.0-win64.exe", current), "Cache: newer installer should be kept.");
    Check(tintide::ShouldDeleteCachedUpdateFile("Tintide-Setup-v0.3.0-win64.exe.part", current), "Cache: leftover .part should be deleted.");
    Check(!tintide::ShouldDeleteCachedUpdateFile("notes.txt", current), "Cache: unrelated file must not be deleted.");
}

void TestAllowedUrlsAndDigest() {
    Check(tintide::IsAllowedGitHubHttpsUrl("https://api.github.com/repos/Ainscel/Tintide/releases/latest"), "URL: api.github.com allowed.");
    Check(tintide::IsAllowedGitHubHttpsUrl("https://github.com/Ainscel/Tintide/releases/download/v0.2.0/Tintide-Setup-v0.2.0-win64.exe"), "URL: github.com allowed.");
    Check(tintide::IsAllowedGitHubHttpsUrl("https://objects.githubusercontent.com/github-production-release-asset/123"), "URL: objects.githubusercontent.com allowed.");
    Check(tintide::IsAllowedGitHubHttpsUrl("https://release-assets.githubusercontent.com/asset/123"), "URL: release-assets.githubusercontent.com allowed.");

    Check(!tintide::IsAllowedGitHubHttpsUrl("http://github.com/Ainscel/Tintide/releases"), "URL: plain HTTP must be rejected.");
    Check(!tintide::IsAllowedGitHubHttpsUrl("https://evil.com/Tintide-Setup-v0.2.0-win64.exe"), "URL: non-GitHub domain must be rejected.");
    Check(!tintide::IsAllowedGitHubHttpsUrl("https://github.com@evil.com/foo"), "URL: userinfo spoofing must be rejected.");
    Check(!tintide::IsAllowedGitHubHttpsUrl("https://github.com:444/foo"), "URL: custom port must be rejected.");
    Check(!tintide::IsAllowedGitHubHttpsUrl("https://github.com"), "URL: missing path must be rejected.");

    const auto digest = tintide::ParseSha256DigestField(
        "sha256:ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789"
    );
    Check(
        digest.has_value() && *digest == "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789",
        "Digest: valid sha256 digest should normalize to lowercase."
    );
    Check(!tintide::ParseSha256DigestField("sha512:abcdef").has_value(), "Digest: non-sha256 algorithm must fail.");
    Check(!tintide::ParseSha256DigestField("sha256:1234").has_value(), "Digest: short hex must fail.");
    Check(!tintide::ParseSha256DigestField("sha256:zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz").has_value(), "Digest: non-hex must fail.");
}

void TestValidReleaseJsonParsing() {
    const std::string json =
        "\xEF\xBB\xBF{"
        "\"url\":\"https://api.github.com/repos/Ainscel/Tintide/releases/123\","
        "\"html_url\":\"https://github.com/Ainscel/Tintide/releases/tag/v0.2.0\","
        "\"id\":309279660,"
        "\"tag_name\":\"v0.2.0\","
        "\"name\":\"Tintide v0.2.0\","
        "\"draft\":false,"
        "\"prerelease\":false,"
        "\"body\":\"Release notes with emoji \\uD83D\\uDE80 and \\\"quotes\\\"\","
        "\"assets\":["
        "  {\"name\":\"README.txt\",\"size\":42,\"digest\":null,\"browser_download_url\":\"https://github.com/Ainscel/Tintide/releases/download/v0.2.0/README.txt\"},"
        "  {"
        "    \"name\":\"Tintide-Setup-v0.2.0-win64.exe\","
        "    \"size\":2456789,"
        "    \"digest\":\"sha256:0123456789ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef\","
        "    \"browser_download_url\":\"https://github.com/Ainscel/Tintide/releases/download/v0.2.0/Tintide-Setup-v0.2.0-win64.exe\""
        "  }"
        "]"
        "}";

    const tintide::ReleaseParseResult res = tintide::ParseGitHubLatestReleaseJson(json);
    Check(res.ok, "ValidRelease: parse must succeed: " + res.errorMessage);
    Check(res.release.version == (tintide::SemVer{0, 2, 0}), "ValidRelease: version mismatch.");
    Check(res.release.tagName == "v0.2.0", "ValidRelease: tagName mismatch.");
    Check(res.release.assetName == "Tintide-Setup-v0.2.0-win64.exe", "ValidRelease: assetName mismatch.");
    Check(res.release.sizeBytes == 2456789u, "ValidRelease: sizeBytes mismatch.");
    Check(
        res.release.expectedSha256Hex == "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
        "ValidRelease: expectedSha256Hex mismatch."
    );
    Check(
        res.release.downloadUrl == "https://github.com/Ainscel/Tintide/releases/download/v0.2.0/Tintide-Setup-v0.2.0-win64.exe",
        "ValidRelease: downloadUrl mismatch."
    );
    Check(
        res.release.releasePageUrl == "https://github.com/Ainscel/Tintide/releases/tag/v0.2.0",
        "ValidRelease: releasePageUrl mismatch."
    );
}

void TestFailClosedReleaseRejections() {
    // 1. Draft release rejected
    {
        const auto res = tintide::ParseGitHubLatestReleaseJson(
            R"JSON({"tag_name":"v0.2.0","draft":true,"prerelease":false,"assets":[]})JSON"
        );
        Check(!res.ok && res.errorCode == tintide::ReleaseParseError::IsDraftOrPrerelease, "Reject: draft must fail.");
    }
    // 2. Prerelease rejected
    {
        const auto res = tintide::ParseGitHubLatestReleaseJson(
            R"JSON({"tag_name":"v0.2.0","draft":false,"prerelease":true,"assets":[]})JSON"
        );
        Check(!res.ok && res.errorCode == tintide::ReleaseParseError::IsDraftOrPrerelease, "Reject: prerelease must fail.");
    }
    // 3. Prerelease tag string rejected even if prerelease flag is false
    {
        const auto res = tintide::ParseGitHubLatestReleaseJson(
            R"JSON({"tag_name":"v0.2.0-rc1","draft":false,"prerelease":false,"assets":[]})JSON"
        );
        Check(!res.ok && res.errorCode == tintide::ReleaseParseError::InvalidTagVersion, "Reject: rc tag must fail.");
    }
    // 4. Missing digest (null) rejected (Fail-Closed)
    {
        const auto res = tintide::ParseGitHubLatestReleaseJson(
            R"JSON({
                "tag_name":"v0.2.0","draft":false,"prerelease":false,
                "assets":[{
                    "name":"Tintide-Setup-v0.2.0-win64.exe",
                    "size":12345,
                    "digest":null,
                    "browser_download_url":"https://github.com/Ainscel/Tintide/releases/download/v0.2.0/Tintide-Setup-v0.2.0-win64.exe"
                }]
            })JSON"
        );
        Check(!res.ok && res.errorCode == tintide::ReleaseParseError::MissingOrInvalidDigest, "Reject: null digest must fail.");
    }
    // 5. Missing matching installer asset (version mismatch)
    {
        const auto res = tintide::ParseGitHubLatestReleaseJson(
            R"JSON({
                "tag_name":"v0.2.0","draft":false,"prerelease":false,
                "assets":[{
                    "name":"Tintide-Setup-v0.1.0-win64.exe",
                    "size":12345,
                    "digest":"sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                    "browser_download_url":"https://github.com/Ainscel/Tintide/releases/download/v0.2.0/Tintide-Setup-v0.1.0-win64.exe"
                }]
            })JSON"
        );
        Check(!res.ok && res.errorCode == tintide::ReleaseParseError::MissingInstallerAsset, "Reject: mismatched asset version must fail.");
    }
    // 6. Disallowed download URL
    {
        const auto res = tintide::ParseGitHubLatestReleaseJson(
            R"JSON({
                "tag_name":"v0.2.0","draft":false,"prerelease":false,
                "assets":[{
                    "name":"Tintide-Setup-v0.2.0-win64.exe",
                    "size":12345,
                    "digest":"sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                    "browser_download_url":"https://mirror.example.com/Tintide-Setup-v0.2.0-win64.exe"
                }]
            })JSON"
        );
        Check(!res.ok && res.errorCode == tintide::ReleaseParseError::InvalidDownloadUrl, "Reject: non-GitHub download URL must fail.");
    }
    // 7. Malformed JSON
    {
        const auto res = tintide::ParseGitHubLatestReleaseJson("{not valid json");
        Check(!res.ok && res.errorCode == tintide::ReleaseParseError::InvalidJson, "Reject: malformed JSON must fail.");
    }
}

void TestUpdateNotificationPolicy() {
    // No update or empty tag never notifies
    Check(!tintide::ShouldShowUpdateNotification("once", false, "v0.2.0", "", false), "Notify: no update must not notify.");
    Check(!tintide::ShouldShowUpdateNotification("every_launch", false, "v0.2.0", "", false), "Notify: no update must not notify.");
    Check(!tintide::ShouldShowUpdateNotification("once", true, "", "", false), "Notify: empty tag must not notify.");

    // "off" or unknown never notifies
    Check(!tintide::ShouldShowUpdateNotification("off", true, "v0.2.0", "", false), "Notify: off mode must not notify.");
    Check(!tintide::ShouldShowUpdateNotification("invalid", true, "v0.2.0", "", false), "Notify: invalid mode must not notify.");

    // "once" notifies once per unique tag
    Check(tintide::ShouldShowUpdateNotification("once", true, "v0.2.0", "", false), "Notify: once notifies for new tag.");
    Check(!tintide::ShouldShowUpdateNotification("once", true, "v0.2.0", "v0.2.0", false), "Notify: once suppresses same tag.");
    Check(tintide::ShouldShowUpdateNotification("once", true, "v0.3.0", "v0.2.0", true), "Notify: once notifies again for newer tag.");

    // "every_launch" notifies once per process launch regardless of lastNotifiedTag
    Check(tintide::ShouldShowUpdateNotification("every_launch", true, "v0.2.0", "v0.2.0", false), "Notify: every_launch notifies on new launch.");
    Check(!tintide::ShouldShowUpdateNotification("every_launch", true, "v0.2.0", "", true), "Notify: every_launch suppresses duplicate in same launch.");
}

} // namespace

int main() {
    TestSemVerParsingAndComparison();
    TestInstallerFilenameAndCachePolicy();
    TestAllowedUrlsAndDigest();
    TestValidReleaseJsonParsing();
    TestFailClosedReleaseRejections();
    TestUpdateNotificationPolicy();

    if (gFailures == 0) {
        std::cout << "[PASS] All update_tests passed (6 suites).\n";
        return 0;
    }
    std::cerr << "[FAIL] update_tests failed with " << gFailures << " failure(s).\n";
    return 1;
}
