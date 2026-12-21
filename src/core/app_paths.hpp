#pragma once

#include <filesystem>

namespace tintide {

// Resolves %LOCALAPPDATA%\Tintide via SHGetKnownFolderPath(FOLDERID_LocalAppData),
// falling back to std::filesystem::temp_directory_path() / L"Tintide" on failure.
[[nodiscard]] std::filesystem::path GetLocalAppDataRootDir();

[[nodiscard]] std::filesystem::path GetDefaultConfigPath();
[[nodiscard]] std::filesystem::path GetDefaultLogDirectory();
[[nodiscard]] std::filesystem::path GetTapRuntimeDirectory();
[[nodiscard]] std::filesystem::path GetUpdatesDirectory();

} // namespace tintide
