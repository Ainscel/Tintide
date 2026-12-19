#pragma once

#include <string>
#include <string_view>

namespace tintide::tap {

// Thread-safe append-only file logger targeting %TEMP%\tintide_tap.log.
// NEVER call from DllMain.
class TapLogger {
public:
    static TapLogger& Instance();

    void Info(std::string_view message);
    void Warn(std::string_view message);
    void Error(std::string_view message);

    static std::string FormatHResult(long hr);
    static std::string WideToUtf8(std::wstring_view wide);

private:
    TapLogger() = default;
    void Write(std::string_view level, std::string_view message);
};

} // namespace tintide::tap
