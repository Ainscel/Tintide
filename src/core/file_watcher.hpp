#pragma once

#include "core/raii.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <thread>

namespace tintide {

// Debounced single-file watcher built on overlapped ReadDirectoryChangesW.
// Handles atomic-rename editor saves and sharing-violation retries cleanly.
class FileWatcher {
public:
    using ChangeCallback = std::function<void(const std::string& content)>;

    FileWatcher() = default;
    ~FileWatcher();

    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;

    bool Start(
        const std::filesystem::path& targetFile,
        ChangeCallback onChanged,
        std::uint32_t debounceMs = 80u
    );
    void Stop();

    [[nodiscard]] bool IsRunning() const noexcept { return workerThread_.joinable(); }
    [[nodiscard]] const std::filesystem::path& TargetPath() const noexcept { return targetFile_; }

    static bool ReadFileWithRetry(
        const std::filesystem::path& filePath,
        std::string& outContent,
        std::string& outError,
        int maxAttempts = 6,
        std::uint32_t retryDelayMs = 25u
    );
    static std::uint64_t HashBytesFnv1a(std::string_view data) noexcept;

private:
    void WatchLoop();

    std::filesystem::path targetFile_;
    std::wstring targetFilename_;
    ChangeCallback onChanged_;
    std::uint32_t debounceMs_ = 80u;
    std::uint64_t lastHash_ = 0;
    bool hasLastHash_ = false;

    UniqueHandle dirHandle_;
    UniqueHandle stopEvent_;
    UniqueHandle ioEvent_;
    std::jthread workerThread_;
};

} // namespace tintide
