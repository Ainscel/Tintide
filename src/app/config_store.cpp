#include "app/config_store.hpp"

#include "core/config_codec.hpp"
#include "core/logger.hpp"

#include <fstream>
#include <iomanip>
#include <sstream>

namespace tintide {

namespace {

std::string SummarizeConfig(const AppConfig& cfg) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2)
        << "flowSpeed=" << cfg.flowSpeed
        << ", laziness=" << cfg.laziness
        << ", slopeWidth=" << cfg.tideSlopeWidth
        << ", winPct=" << cfg.windowColorPercent << "%"
        << ", sharp=" << cfg.streamSharpness
        << ", shoreline=" << (cfg.enableShoreline ? "on" : "off")
        << "(" << cfg.shorelineMinPx << "~" << cfg.shorelineMaxPx << "px)"
        << ", bowWave=" << (cfg.enableBowWave ? "on" : "off")
        << ", trayMode=" << cfg.trayReadabilityMode
        << ", colorMode=" << cfg.colorMode
        << ", wpAbove=" << (cfg.wallpaperSampleAboveTaskbar ? "on" : "off")
        << ", winSample=" << cfg.windowSampleMode
        << ", borderStartPx=" << cfg.windowBorderStartPx
        << ", debounceLvl=" << cfg.colorDebounceLevel
        << ", preset=" << cfg.colorPreset
        << ", wpPreset=" << cfg.wallpaperColorPreset
        << ", fullDepth=" << cfg.submergedFullDepth
        << ", startTide=" << cfg.windowPigmentStartTide
        << ", follow=" << cfg.slopeFlowFollow
        << ", autoUpdate=" << (cfg.autoCheckUpdate ? "on" : "off")
        << ", updateNotify=" << cfg.updateNotifyMode;
    return oss.str();
}

} // namespace

bool ConfigStore::Initialize(const std::filesystem::path& configPath) {
    Stop();
    configPath_ = configPath;
    const std::string displayPath = Logger::WideToUtf8(configPath_.wstring());

    std::error_code ec;
    if (!std::filesystem::exists(configPath_, ec)) {
        const AppConfig defaults{};
        const std::string serialized = SerializeConfigJson(defaults);
        std::ofstream out(configPath_, std::ios::out | std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
            out.flush();
            if (out.good()) {
                LogInfo("ConfigStore", "Created default config at '" + displayPath + "'.");
            } else {
                LogWarn("ConfigStore", "Write stream error while creating default config '" + displayPath + "'.");
            }
        } else {
            LogWarn("ConfigStore", "Could not create default config at '" + displayPath + "'; using in-memory defaults.");
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            config_ = defaults;
        }
        generation_.fetch_add(1, std::memory_order_release);
        LogInfo("ConfigStore", "Active config: " + SummarizeConfig(defaults));
    } else {
        std::string content;
        std::string readErr;
        if (FileWatcher::ReadFileWithRetry(configPath_, content, readErr)) {
            if (!ApplyJsonText(content, false)) {
                LogWarn(
                    "ConfigStore",
                    "Startup config '" + displayPath + "' is invalid; using built-in defaults without overwriting file."
                );
                generation_.fetch_add(1, std::memory_order_release);
            }
        } else {
            LogError("ConfigStore", "Failed to read '" + displayPath + "': " + readErr + "; using built-in defaults.");
            generation_.fetch_add(1, std::memory_order_release);
        }
    }

    if (!watcher_.Start(
            configPath_,
            [this](const std::string& content) {
                ApplyJsonText(content, true);
            },
            80u)) {
        LogWarn("ConfigStore", "FileWatcher failed to start for '" + displayPath + "'; config hot-reload disabled.");
        return false;
    }

    return true;
}

void ConfigStore::SetOnConfigChanged(std::function<void()> callback) {
    std::lock_guard<std::mutex> lock(callbackMutex_);
    onConfigChanged_ = std::move(callback);
}

void ConfigStore::Stop() {
    watcher_.Stop();
}

void ConfigStore::UpdateInMemory(const AppConfig& config) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = config;
    }
    generation_.fetch_add(1, std::memory_order_release);
    NotifyConfigChanged();
}

bool ConfigStore::SaveToDisk(const AppConfig& config) {
    const std::string serialized = SerializeConfigJson(config);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = config;
        lastSelfWrittenJson_ = serialized;
        lastSelfWriteTime_ = std::chrono::steady_clock::now();
    }
    generation_.fetch_add(1, std::memory_order_release);
    NotifyConfigChanged();

    const std::string displayPath = Logger::WideToUtf8(configPath_.wstring());
    std::ofstream out(configPath_, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        LogError("ConfigStore", "SaveToDisk failed to open '" + displayPath + "' for writing.");
        return false;
    }
    out.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    out.flush();
    if (!out.good()) {
        LogError("ConfigStore", "SaveToDisk encountered stream write error for '" + displayPath + "'.");
        return false;
    }
    LogInfo("ConfigStore", "Saved config from UI: " + SummarizeConfig(config));
    return true;
}

void ConfigStore::NotifyConfigChanged() const {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(callbackMutex_);
        cb = onConfigChanged_;
    }
    if (cb) {
        cb();
    }
}

bool ConfigStore::ApplyJsonText(std::string_view jsonText, bool isHotReload) {
    if (isHotReload) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!lastSelfWrittenJson_.empty() && jsonText == lastSelfWrittenJson_) {
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - lastSelfWriteTime_
            ).count();
            if (elapsedMs >= 0 && elapsedMs <= 800) {
                return true;
            }
        }
    }

    const std::string displayPath = Logger::WideToUtf8(configPath_.wstring());
    const ConfigParseResult parsed = ParseConfigJson(jsonText);
    if (!parsed.ok) {
        LogError(
            "ConfigStore",
            std::string(isHotReload ? "Hot-reload parse failed" : "Startup parse failed") +
                " for '" + displayPath + "': " + parsed.error +
                (isHotReload ? " (previous valid config remains active)." : "")
        );
        return false;
    }

    for (const std::string& warn : parsed.warnings) {
        LogWarn("ConfigStore", "Config warning (" + displayPath + "): " + warn);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        config_ = parsed.config;
    }

    // On startup, seamlessly upgrade older config.json files by writing back newly added schema fields
    // while preserving 100% of existing user preferences (runs before FileWatcher starts).
    if (!isHotReload && parsed.hasMissingCanonicalFields) {
        const std::string upgraded = SerializeConfigJson(parsed.config);
        std::ofstream out(configPath_, std::ios::out | std::ios::binary | std::ios::trunc);
        if (out.is_open()) {
            out.write(upgraded.data(), static_cast<std::streamsize>(upgraded.size()));
            out.flush();
            if (out.good()) {
                LogInfo("ConfigStore", "Upgraded existing config.json with newly added default fields.");
            } else {
                LogWarn("ConfigStore", "Write stream error while upgrading config.json schema.");
            }
        } else {
            LogWarn("ConfigStore", "Could not open config.json for schema upgrade; in-memory defaults active.");
        }
    }

    generation_.fetch_add(1, std::memory_order_release);
    if (isHotReload) {
        NotifyConfigChanged();
    }

    LogInfo(
        "ConfigStore",
        std::string(isHotReload ? "Hot-reloaded config: " : "Loaded config: ") +
            SummarizeConfig(parsed.config)
    );
    return true;
}

AppConfig ConfigStore::CurrentConfig() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return config_;
}

bool ConfigStore::PollLatest(std::uint64_t& inOutGeneration, AppConfig& outConfig) const {
    const std::uint64_t currentGen = generation_.load(std::memory_order_acquire);
    if (currentGen == inOutGeneration) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        outConfig = config_;
    }
    inOutGeneration = currentGen;
    return true;
}

} // namespace tintide
