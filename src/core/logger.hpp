#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace tintide {

enum class LogLevel : std::uint8_t {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3
};

class Logger {
public:
    static Logger& Instance();

    // Initializes log file path (defaulting to %LOCALAPPDATA%\Tintide\logs\tintide.log
    // unless preferredLogDir overrides it, e.g., during local Debug builds).
    bool Initialize(const std::filesystem::path& preferredLogDir = {});
    void Shutdown();

    void SetMinLevel(LogLevel level) noexcept;
    [[nodiscard]] LogLevel MinLevel() const noexcept;

    void Log(LogLevel level, std::string_view component, std::string_view message);
    [[nodiscard]] std::filesystem::path LogFilePath() const;

    static std::string FormatHResult(long hr);
    static std::string FormatWin32Error(unsigned long err);
    static std::string WideToUtf8(std::wstring_view wide);
    static std::wstring Utf8ToWide(std::string_view utf8);

private:
    Logger() = default;
    ~Logger();

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;
};

inline void LogDebug(std::string_view component, std::string_view msg) {
    Logger::Instance().Log(LogLevel::Debug, component, msg);
}

inline void LogInfo(std::string_view component, std::string_view msg) {
    Logger::Instance().Log(LogLevel::Info, component, msg);
}

inline void LogWarn(std::string_view component, std::string_view msg) {
    Logger::Instance().Log(LogLevel::Warn, component, msg);
}

inline void LogError(std::string_view component, std::string_view msg) {
    Logger::Instance().Log(LogLevel::Error, component, msg);
}

} // namespace tintide
