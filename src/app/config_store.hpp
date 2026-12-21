#pragma once

#include "core/config.hpp"
#include "core/file_watcher.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>

namespace tintide {

// Manages user config (%LOCALAPPDATA%\Tintide\config.json by default): auto-creates defaults
// if missing, watches changes (~80ms debounce), supports live in-memory updates and debounced
// disk writes with self-write suppression, and retains the last valid AppConfig on errors.
class ConfigStore {
public:
    ConfigStore() = default;
    ~ConfigStore() { Stop(); }

    ConfigStore(const ConfigStore&) = delete;
    ConfigStore& operator=(const ConfigStore&) = delete;

    bool Initialize(const std::filesystem::path& configPath);
    void SetOnConfigChanged(std::function<void()> callback);
    void Stop();

    // Immediately applies config in memory and notifies listeners without touching disk.
    void UpdateInMemory(const AppConfig& config);

    // Updates in-memory config and persists config.json while suppressing FileWatcher echo.
    bool SaveToDisk(const AppConfig& config);

    [[nodiscard]] AppConfig CurrentConfig() const;
    bool PollLatest(std::uint64_t& inOutGeneration, AppConfig& outConfig) const;
    [[nodiscard]] const std::filesystem::path& ConfigPath() const noexcept { return configPath_; }

private:
    bool ApplyJsonText(std::string_view jsonText, bool isHotReload);
    void NotifyConfigChanged() const;

    std::filesystem::path configPath_;
    mutable std::mutex mutex_;
    AppConfig config_{};
    std::string lastSelfWrittenJson_;
    std::chrono::steady_clock::time_point lastSelfWriteTime_{};
    std::atomic<std::uint64_t> generation_{0};
    mutable std::mutex callbackMutex_;
    std::function<void()> onConfigChanged_;
    FileWatcher watcher_;
};

} // namespace tintide
