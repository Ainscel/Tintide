#pragma once

#include <filesystem>

namespace tintide {

// Manages per-user Windows auto-start registration under
// HKCU\Software\Microsoft\Windows\CurrentVersion\Run (value "Tintide").
class StartupManager {
public:
    [[nodiscard]] static bool QueryEnabled(const std::filesystem::path& exePath);
    static bool SetEnabled(bool enabled, const std::filesystem::path& exePath);
    static void ReconcilePathIfMoved(const std::filesystem::path& exePath);
};

} // namespace tintide
