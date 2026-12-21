#pragma once

#include <filesystem>

namespace tintide {

// Manages zero-delay per-user Windows logon auto-start via Task Scheduler 2.0
// (task name: \TintideAutoStart_<UserSID>, TASK_TRIGGER_LOGON, PT0S delay, LUA run level).
class StartupManager {
public:
    [[nodiscard]] static bool QueryEnabled(const std::filesystem::path& exePath);
    static bool SetEnabled(bool enabled, const std::filesystem::path& exePath);

    // Removes all TintideAutoStart_* scheduled tasks accessible to the caller
    // as well as any legacy HKCU\Software\Microsoft\Windows\CurrentVersion\Run\Tintide entry.
    static bool CleanupAllStartups();
};

} // namespace tintide
