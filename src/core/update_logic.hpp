#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace tintide {

struct SemVer {
    int major = 0;
    int minor = 0;
    int patch = 0;

    [[nodiscard]] auto operator<=>(const SemVer&) const noexcept = default;
};

enum class ReleaseParseError {
    None = 0,
    InvalidJson,
    IsDraftOrPrerelease,
    InvalidTagVersion,
    MissingInstallerAsset,
    InvalidAssetName,
    MissingOrInvalidDigest,
    InvalidDownloadUrl
};

struct ReleaseAssetInfo {
    SemVer version{};
    std::string tagName;
    std::string releasePageUrl;
    std::string assetName;
    std::string downloadUrl;
    std::string expectedSha256Hex; // lowercase 64-char hex from GitHub native assets[].digest
    std::uint64_t sizeBytes = 0;
};

struct ReleaseParseResult {
    bool ok = false;
    ReleaseParseError errorCode = ReleaseParseError::None;
    std::string errorMessage;
    ReleaseAssetInfo release{};
};

// Pure C++20 update contract helpers (ZERO Windows/DX/WinRT/third-party dependencies).
[[nodiscard]] std::optional<SemVer> ParseStableSemVer(std::string_view text) noexcept;
[[nodiscard]] std::string FormatSemVer(const SemVer& version);
[[nodiscard]] std::string FormatSemVerTag(const SemVer& version);
[[nodiscard]] bool IsUpdateAvailable(const SemVer& current, const SemVer& latest) noexcept;

// Validates and extracts SemVer from "Tintide-Setup-v<X.Y.Z>-win64.exe" (rejects path separators).
[[nodiscard]] std::optional<SemVer> ParseInstallerFilenameVersion(std::string_view filename) noexcept;

// Startup cache cleanup policy for %LOCALAPPDATA%\Tintide\updates\:
// deletes leftover *.part files and Tintide installers with version <= currentVersion.
[[nodiscard]] bool ShouldDeleteCachedUpdateFile(std::string_view filename, const SemVer& currentVersion) noexcept;

// Strict HTTPS allowlist for official GitHub release & download origins.
[[nodiscard]] bool IsAllowedGitHubHttpsUrl(std::string_view url) noexcept;

// Validates GitHub native asset digest ("sha256:<64-hex>") and normalizes to lowercase 64-hex.
[[nodiscard]] std::optional<std::string> ParseSha256DigestField(std::string_view digest) noexcept;

// Strict fail-closed parser for GET /repos/Ainscel/Tintide/releases/latest JSON.
[[nodiscard]] ReleaseParseResult ParseGitHubLatestReleaseJson(std::string_view jsonText);

// Determines whether a system update notification should be displayed.
// notifyMode: "off" (never), "once" (once per unique availableTag), or "every_launch" (once per process launch).
[[nodiscard]] bool ShouldShowUpdateNotification(
    std::string_view notifyMode,
    bool hasAvailableUpdate,
    std::string_view availableTag,
    std::string_view lastNotifiedTag,
    bool notifiedThisLaunch
) noexcept;

} // namespace tintide
