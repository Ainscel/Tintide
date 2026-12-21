#include "tap/tap_logger.hpp"

#include "core/raii.hpp"

#include <Windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace tintide::tap {

namespace {

struct TapLoggerState {
    std::mutex mutex;
    std::filesystem::path logPath;
    std::uintmax_t approxBytes = 0;
    bool pathResolved = false;
};

TapLoggerState& GetTapLoggerState() {
    static TapLoggerState state;
    return state;
}

constexpr std::uintmax_t kMaxTapLogBytes = 2u * 1024u * 1024u;

void RotateTapLogIfOversized(const std::filesystem::path& logFile) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(logFile, ec);
    if (ec || size <= kMaxTapLogBytes) {
        return;
    }
    std::filesystem::path prevFile = logFile;
    prevFile.replace_extension(L".prev.log");
    ::MoveFileExW(logFile.c_str(), prevFile.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::filesystem::path ResolveTapLogPath() {
    wchar_t tempDir[MAX_PATH]{};
    const DWORD len = ::GetTempPathW(MAX_PATH, tempDir);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(tempDir) / L"tintide_tap.log";
    }
    return std::filesystem::path(L"C:\\Windows\\Temp\\tintide_tap.log");
}

std::string CurrentTimestamp() {
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char buf[64]{};
    std::snprintf(
        buf,
        sizeof(buf),
        "%04u-%02u-%02u %02u:%02u:%02u.%03u",
        st.wYear,
        st.wMonth,
        st.wDay,
        st.wHour,
        st.wMinute,
        st.wSecond,
        st.wMilliseconds
    );
    return std::string(buf);
}

std::string FormatSystemError(DWORD code) {
    LPWSTR rawMsg = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD count = ::FormatMessageW(
        flags,
        nullptr,
        code,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&rawMsg),
        0,
        nullptr
    );
    tintide::UniqueLocalMem guard(rawMsg);
    if (count == 0 || rawMsg == nullptr) {
        return "Unknown system error";
    }
    std::wstring msg(rawMsg, count);
    while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
        msg.pop_back();
    }
    return TapLogger::WideToUtf8(msg);
}

} // namespace

TapLogger& TapLogger::Instance() {
    static TapLogger instance;
    return instance;
}

void TapLogger::Info(std::string_view message) {
    Write("INFO ", message);
}

void TapLogger::Warn(std::string_view message) {
    Write("WARN ", message);
}

void TapLogger::Error(std::string_view message) {
    Write("ERROR", message);
}

void TapLogger::Write(std::string_view level, std::string_view message) {
    auto& state = GetTapLoggerState();
    std::lock_guard<std::mutex> lock(state.mutex);

    if (!state.pathResolved) {
        state.logPath = ResolveTapLogPath();
        RotateTapLogIfOversized(state.logPath);
        std::error_code sizeEc;
        const auto existingSize = std::filesystem::file_size(state.logPath, sizeEc);
        state.approxBytes = sizeEc ? 0u : existingSize;
        state.pathResolved = true;
    } else if (state.approxBytes >= kMaxTapLogBytes) {
        RotateTapLogIfOversized(state.logPath);
        std::error_code sizeEc;
        const auto existingSize = std::filesystem::file_size(state.logPath, sizeEc);
        state.approxBytes = sizeEc ? 0u : existingSize;
    }

    std::ostringstream oss;
    oss << "[" << CurrentTimestamp() << "] "
        << "[" << level << "] "
        << "[P:" << ::GetCurrentProcessId() << " T:" << ::GetCurrentThreadId() << "] "
        << message << "\n";
    const std::string line = oss.str();

    std::ofstream out(state.logPath, std::ios::out | std::ios::app | std::ios::binary);
    if (out.is_open()) {
        out.write(line.data(), static_cast<std::streamsize>(line.size()));
        out.flush();
        state.approxBytes += line.size();
    }
}

std::string TapLogger::FormatHResult(long hr) {
    char hex[32]{};
    std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(hex) + " (" + FormatSystemError(static_cast<DWORD>(hr)) + ")";
}

std::string TapLogger::WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        nullptr,
        0,
        nullptr,
        nullptr
    );
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    ::WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        out.data(),
        needed,
        nullptr,
        nullptr
    );
    return out;
}

} // namespace tintide::tap
