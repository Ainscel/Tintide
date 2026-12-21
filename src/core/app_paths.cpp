#include "core/app_paths.hpp"

#include "core/raii.hpp"

#include <KnownFolders.h>
#include <ShlObj.h>

#include <system_error>

namespace tintide {

std::filesystem::path GetLocalAppDataRootDir() {
    PWSTR rawPath = nullptr;
    const HRESULT hr = ::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &rawPath);
    UniqueCoTaskMem pathGuard(rawPath);
    if (SUCCEEDED(hr) && rawPath != nullptr && rawPath[0] != L'\0') {
        return std::filesystem::path(rawPath) / L"Tintide";
    }

    std::error_code ec;
    const std::filesystem::path tempDir = std::filesystem::temp_directory_path(ec);
    if (!ec && !tempDir.empty()) {
        return tempDir / L"Tintide";
    }
    return std::filesystem::path(L"C:\\Windows\\Temp\\Tintide");
}

std::filesystem::path GetDefaultConfigPath() {
    return GetLocalAppDataRootDir() / L"config.json";
}

std::filesystem::path GetDefaultLogDirectory() {
    return GetLocalAppDataRootDir() / L"logs";
}

std::filesystem::path GetTapRuntimeDirectory() {
    return GetLocalAppDataRootDir() / L"tap_runtime";
}

std::filesystem::path GetUpdatesDirectory() {
    return GetLocalAppDataRootDir() / L"updates";
}

} // namespace tintide
