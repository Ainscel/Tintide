#pragma once

#include "core/config.hpp"
#include "core/file_watcher.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>

namespace tintide {

// Manages portable <exeDir>/config.json: auto-creates defaults if missing,
// watches changes (~80ms debounce), and retains the last valid AppConfig on syntax/type errors.
class ConfigStore {
public:
    ConfigStore() = default;
    ~ConfigStore() { Stop(); }

    ConfigStore(const ConfigStore&) = delete;
    ConfigStore& operator=(const ConfigStore&) = delete;

    bool Initialize(const std::filesystem::path& configPath);
    void SetOnConfigChanged(std::function<void()> callback);
    void Stop();

    [[nodiscard]] AppConfig CurrentConfig() const;
    bool PollLatest(std::uint64_t& inOutGeneration, AppConfig& outConfig) const;
    [[nodiscard]] const std::filesystem::path& ConfigPath() const noexcept { return configPath_; }

private:
    bool ApplyJsonText(std::string_view jsonText, bool isHotReload);
    void NotifyConfigChanged() const;

    std::filesystem::path configPath_;
    mutable std::mutex mutex_;
    AppConfig config_{};
    std::atomic<std::uint64_t> generation_{0};
    mutable std::mutex callbackMutex_;
    std::function<void()> onConfigChanged_;
    FileWatcher watcher_;
};

} // namespace tintide
