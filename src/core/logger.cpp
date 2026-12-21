#include "core/logger.hpp"

#include "core/app_paths.hpp"
#include "core/raii.hpp"

#include <Windows.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

namespace tintide {

namespace {

struct LoggerState {
    std::mutex mutex;
    std::ofstream stream;
    std::filesystem::path logPath;
    std::uintmax_t currentFileBytes = 0;
    std::atomic<std::uint8_t> minLevel{static_cast<std::uint8_t>(LogLevel::Info)};
    bool initialized = false;
};

LoggerState& GetState() {
    static LoggerState state;
    return state;
}

const char* LevelTag(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
    }
    return "INFO ";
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

std::filesystem::path GetFallbackAppDataLogDir() {
    return GetDefaultLogDirectory();
}

constexpr std::uintmax_t kMaxLogFileBytes = 2u * 1024u * 1024u;

void RotateLogIfOversized(const std::filesystem::path& logFile) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(logFile, ec);
    if (ec || size <= kMaxLogFileBytes) {
        return;
    }
    std::filesystem::path prevFile = logFile;
    prevFile.replace_extension(L".prev.log");
    ::MoveFileExW(logFile.c_str(), prevFile.c_str(), MOVEFILE_REPLACE_EXISTING);
}

bool TryOpenLogInDir(LoggerState& state, const std::filesystem::path& dir) {
    if (dir.empty()) {
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return false;
    }
    const auto candidate = dir / L"tintide.log";
    RotateLogIfOversized(candidate);
    state.stream.open(candidate, std::ios::out | std::ios::app | std::ios::binary);
    if (!state.stream.is_open()) {
        return false;
    }
    std::error_code sizeEc;
    const auto existingSize = std::filesystem::file_size(candidate, sizeEc);
    state.currentFileBytes = sizeEc ? 0u : existingSize;
    state.logPath = candidate;
    state.initialized = true;
    return true;
}

void RotateOpenLogIfNeeded(LoggerState& state) {
    if (!state.stream.is_open() || state.logPath.empty() || state.currentFileBytes < kMaxLogFileBytes) {
        return;
    }
    state.stream.flush();
    state.stream.close();

    std::filesystem::path prevFile = state.logPath;
    prevFile.replace_extension(L".prev.log");
    ::MoveFileExW(state.logPath.c_str(), prevFile.c_str(), MOVEFILE_REPLACE_EXISTING);

    state.stream.open(state.logPath, std::ios::out | std::ios::trunc | std::ios::binary);
    state.currentFileBytes = 0;
}

std::string FormatSystemMessage(DWORD code) {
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
    UniqueLocalMem guard(rawMsg);
    if (count == 0 || rawMsg == nullptr) {
        return "Unknown system error";
    }
    std::wstring msg(rawMsg, count);
    while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
        msg.pop_back();
    }
    return Logger::WideToUtf8(msg);
}

} // namespace

Logger& Logger::Instance() {
    static Logger instance;
    return instance;
}

Logger::~Logger() {
    Shutdown();
}

bool Logger::Initialize(const std::filesystem::path& preferredLogDir) {
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.initialized && state.stream.is_open()) {
        return true;
    }

    if (TryOpenLogInDir(state, preferredLogDir)) {
        return true;
    }
    if (TryOpenLogInDir(state, GetFallbackAppDataLogDir())) {
        return true;
    }
    return false;
}

void Logger::Shutdown() {
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.stream.is_open()) {
        state.stream.flush();
        state.stream.close();
    }
    state.initialized = false;
}

void Logger::SetMinLevel(LogLevel level) noexcept {
    GetState().minLevel.store(static_cast<std::uint8_t>(level), std::memory_order_relaxed);
}

LogLevel Logger::MinLevel() const noexcept {
    return static_cast<LogLevel>(GetState().minLevel.load(std::memory_order_relaxed));
}

void Logger::Log(LogLevel level, std::string_view component, std::string_view message) {
    auto& state = GetState();
    if (static_cast<std::uint8_t>(level) < state.minLevel.load(std::memory_order_relaxed)) {
        return;
    }

    std::lock_guard<std::mutex> lock(state.mutex);

    const DWORD pid = ::GetCurrentProcessId();
    const DWORD tid = ::GetCurrentThreadId();

    std::ostringstream oss;
    oss << "[" << CurrentTimestamp() << "] "
        << "[" << LevelTag(level) << "] "
        << "[P:" << pid << " T:" << tid << "] "
        << "[" << component << "] "
        << message << "\n";
    const std::string line = oss.str();

    if (state.stream.is_open()) {
        RotateOpenLogIfNeeded(state);
        if (state.stream.is_open()) {
            state.stream.write(line.data(), static_cast<std::streamsize>(line.size()));
            state.currentFileBytes += line.size();
            if (level >= LogLevel::Warn) {
                state.stream.flush();
            }
        }
    }

#ifdef _DEBUG
    const std::wstring wideLine = Utf8ToWide(line);
    ::OutputDebugStringW(wideLine.c_str());
#endif
}

std::filesystem::path Logger::LogFilePath() const {
    auto& state = GetState();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.logPath;
}

std::string Logger::FormatHResult(long hr) {
    char hex[32]{};
    std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(hex) + " (" + FormatSystemMessage(static_cast<DWORD>(hr)) + ")";
}

std::string Logger::FormatWin32Error(unsigned long err) {
    char buf[48]{};
    std::snprintf(buf, sizeof(buf), "Win32=%lu (0x%08lX)", err, err);
    return std::string(buf) + " (" + FormatSystemMessage(static_cast<DWORD>(err)) + ")";
}

std::string Logger::WideToUtf8(std::wstring_view wide) {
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

std::wstring Logger::Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8,
        0,
        utf8.data(),
        static_cast<int>(utf8.size()),
        nullptr,
        0
    );
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8,
        0,
        utf8.data(),
        static_cast<int>(utf8.size()),
        out.data(),
        needed
    );
    return out;
}

} // namespace tintide
