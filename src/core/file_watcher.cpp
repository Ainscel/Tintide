#include "core/file_watcher.hpp"

#include "core/logger.hpp"

#include <algorithm>
#include <chrono>
#include <vector>

namespace tintide {

namespace {

constexpr DWORD kNotifyFilter =
    FILE_NOTIFY_CHANGE_LAST_WRITE |
    FILE_NOTIFY_CHANGE_SIZE |
    FILE_NOTIFY_CHANGE_FILE_NAME |
    FILE_NOTIFY_CHANGE_CREATION;

bool FilenameEqualsIgnoreCase(const wchar_t* namePtr, DWORD nameChars, const std::wstring& expected) noexcept {
    if (namePtr == nullptr || nameChars == 0) {
        return false;
    }
    return ::CompareStringOrdinal(
        namePtr,
        static_cast<int>(nameChars),
        expected.c_str(),
        static_cast<int>(expected.size()),
        TRUE
    ) == CSTR_EQUAL;
}

} // namespace

FileWatcher::~FileWatcher() {
    Stop();
}

std::uint64_t FileWatcher::HashBytesFnv1a(std::string_view data) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    for (unsigned char b : data) {
        hash ^= static_cast<std::uint64_t>(b);
        hash *= 1099511628211ull;
    }
    return hash;
}

bool FileWatcher::ReadFileWithRetry(
    const std::filesystem::path& filePath,
    std::string& outContent,
    std::string& outError,
    int maxAttempts,
    std::uint32_t retryDelayMs
) {
    outContent.clear();
    outError.clear();

    const int attempts = std::max(1, maxAttempts);
    DWORD lastErr = ERROR_SUCCESS;

    for (int attempt = 0; attempt < attempts; ++attempt) {
        UniqueHandle file(::CreateFileW(
            filePath.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
        ));

        if (!file) {
            lastErr = ::GetLastError();
            if (attempt + 1 < attempts &&
                (lastErr == ERROR_SHARING_VIOLATION ||
                 lastErr == ERROR_LOCK_VIOLATION ||
                 lastErr == ERROR_ACCESS_DENIED ||
                 lastErr == ERROR_FILE_NOT_FOUND)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(retryDelayMs));
                continue;
            }
            outError = "CreateFileW failed: " + Logger::FormatWin32Error(lastErr);
            return false;
        }

        LARGE_INTEGER fileSize{};
        if (!::GetFileSizeEx(file.Get(), &fileSize)) {
            lastErr = ::GetLastError();
            outError = "GetFileSizeEx failed: " + Logger::FormatWin32Error(lastErr);
            return false;
        }
        if (fileSize.QuadPart < 0 || fileSize.QuadPart > 16 * 1024 * 1024) {
            outError = "File size out of bounds (" + std::to_string(fileSize.QuadPart) + " bytes).";
            return false;
        }

        const auto totalBytes = static_cast<std::size_t>(fileSize.QuadPart);
        if (totalBytes == 0 && attempt + 1 < attempts) {
            // Editors often truncate before writing; retry briefly before accepting an empty file.
            std::this_thread::sleep_for(std::chrono::milliseconds(retryDelayMs));
            continue;
        }

        std::string buffer(totalBytes, '\0');
        std::size_t offset = 0;
        bool readOk = true;
        while (offset < totalBytes) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(totalBytes - offset, 64u * 1024u));
            DWORD bytesRead = 0;
            if (!::ReadFile(file.Get(), buffer.data() + offset, chunk, &bytesRead, nullptr)) {
                lastErr = ::GetLastError();
                readOk = false;
                break;
            }
            if (bytesRead == 0) {
                break;
            }
            offset += bytesRead;
        }

        if (!readOk) {
            if (attempt + 1 < attempts &&
                (lastErr == ERROR_SHARING_VIOLATION || lastErr == ERROR_LOCK_VIOLATION)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(retryDelayMs));
                continue;
            }
            outError = "ReadFile failed: " + Logger::FormatWin32Error(lastErr);
            return false;
        }

        buffer.resize(offset);
        outContent = std::move(buffer);
        return true;
    }

    outError = "Exhausted read retries: " + Logger::FormatWin32Error(lastErr);
    return false;
}

bool FileWatcher::Start(
    const std::filesystem::path& targetFile,
    ChangeCallback onChanged,
    std::uint32_t debounceMs
) {
    Stop();

    if (targetFile.empty() || !onChanged) {
        LogError("FileWatcher", "Cannot start watcher with empty path or null callback.");
        return false;
    }

    std::error_code ec;
    targetFile_ = std::filesystem::absolute(targetFile, ec);
    if (ec) {
        targetFile_ = targetFile;
    }
    targetFilename_ = targetFile_.filename().wstring();
    const std::filesystem::path watchDir = targetFile_.parent_path();

    if (targetFilename_.empty() || watchDir.empty()) {
        LogError("FileWatcher", "Invalid watch path: " + Logger::WideToUtf8(targetFile_.wstring()));
        return false;
    }

    dirHandle_.Reset(::CreateFileW(
        watchDir.c_str(),
        FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED,
        nullptr
    ));
    if (!dirHandle_) {
        LogError(
            "FileWatcher",
            "CreateFileW(watchDir=" + Logger::WideToUtf8(watchDir.wstring()) + ") failed: " +
                Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }

    stopEvent_.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ioEvent_.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stopEvent_ || !ioEvent_) {
        LogError("FileWatcher", "CreateEventW failed: " + Logger::FormatWin32Error(::GetLastError()));
        dirHandle_.Reset();
        stopEvent_.Reset();
        ioEvent_.Reset();
        return false;
    }

    onChanged_ = std::move(onChanged);
    debounceMs_ = std::clamp<std::uint32_t>(debounceMs, 20u, 2000u);

    std::string initialContent;
    std::string initialErr;
    if (ReadFileWithRetry(targetFile_, initialContent, initialErr, 2, 10u)) {
        lastHash_ = HashBytesFnv1a(initialContent);
        hasLastHash_ = true;
    } else {
        hasLastHash_ = false;
    }

    workerThread_ = std::jthread([this](std::stop_token) {
        WatchLoop();
    });

    LogInfo(
        "FileWatcher",
        "Watching '" + Logger::WideToUtf8(targetFile_.wstring()) +
            "' (debounce=" + std::to_string(debounceMs_) + "ms)."
    );
    return true;
}

void FileWatcher::Stop() {
    if (stopEvent_) {
        ::SetEvent(stopEvent_.Get());
    }
    if (dirHandle_) {
        ::CancelIoEx(dirHandle_.Get(), nullptr);
    }
    if (workerThread_.joinable()) {
        workerThread_.join();
    }
    dirHandle_.Reset();
    stopEvent_.Reset();
    ioEvent_.Reset();
    onChanged_ = nullptr;
}

void FileWatcher::WatchLoop() {
    std::vector<std::uint8_t> notifyBuf(16u * 1024u);
    OVERLAPPED ov{};
    ov.hEvent = ioEvent_.Get();

    auto issueWatch = [&]() -> bool {
        ::ResetEvent(ioEvent_.Get());
        ov = OVERLAPPED{};
        ov.hEvent = ioEvent_.Get();
        const BOOL ok = ::ReadDirectoryChangesW(
            dirHandle_.Get(),
            notifyBuf.data(),
            static_cast<DWORD>(notifyBuf.size()),
            FALSE,
            kNotifyFilter,
            nullptr,
            &ov,
            nullptr
        );
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                LogError(
                    "FileWatcher",
                    "ReadDirectoryChangesW failed for '" + Logger::WideToUtf8(targetFile_.wstring()) +
                        "': " + Logger::FormatWin32Error(err)
                );
                return false;
            }
        }
        return true;
    };

    bool ioPending = issueWatch();
    if (!ioPending) {
        return;
    }

    bool pendingChange = false;
    auto debounceDeadline = std::chrono::steady_clock::now();

    const HANDLE waitHandles[2] = { stopEvent_.Get(), ioEvent_.Get() };

    while (true) {
        DWORD timeoutMs = INFINITE;
        if (pendingChange) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= debounceDeadline) {
                timeoutMs = 0;
            } else {
                const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(debounceDeadline - now).count();
                timeoutMs = static_cast<DWORD>(std::max<long long>(1, remain));
            }
        }

        const DWORD waitRes = ::WaitForMultipleObjects(2, waitHandles, FALSE, timeoutMs);
        if (waitRes == WAIT_OBJECT_0) {
            // Stop requested: cancel pending overlapped I/O and wait so stack OVERLAPPED stays valid.
            if (ioPending) {
                ::CancelIoEx(dirHandle_.Get(), &ov);
                DWORD unused = 0;
                ::GetOverlappedResult(dirHandle_.Get(), &ov, &unused, TRUE);
                ioPending = false;
            }
            break;
        }

        if (waitRes == WAIT_OBJECT_0 + 1) {
            DWORD bytesTransferred = 0;
            const BOOL resOk = ::GetOverlappedResult(dirHandle_.Get(), &ov, &bytesTransferred, FALSE);
            ioPending = false;

            if (!resOk) {
                const DWORD err = ::GetLastError();
                if (err == ERROR_OPERATION_ABORTED) {
                    break;
                }
                LogWarn(
                    "FileWatcher",
                    "GetOverlappedResult failed for '" + Logger::WideToUtf8(targetFile_.wstring()) +
                        "': " + Logger::FormatWin32Error(err)
                );
            } else if (bytesTransferred > 0) {
                std::size_t offset = 0;
                while (offset + sizeof(FILE_NOTIFY_INFORMATION) <= bytesTransferred) {
                    const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(notifyBuf.data() + offset);
                    const DWORD nameChars = info->FileNameLength / sizeof(wchar_t);
                    if (FilenameEqualsIgnoreCase(info->FileName, nameChars, targetFilename_)) {
                        pendingChange = true;
                        debounceDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(debounceMs_);
                    }
                    if (info->NextEntryOffset == 0) {
                        break;
                    }
                    offset += info->NextEntryOffset;
                }
            } else {
                // Buffer overflow (bytesTransferred == 0): treat as potential change to be safe.
                pendingChange = true;
                debounceDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(debounceMs_);
            }

            ioPending = issueWatch();
            if (!ioPending) {
                break;
            }
        } else if (waitRes == WAIT_TIMEOUT && pendingChange) {
            pendingChange = false;

            std::string content;
            std::string readErr;
            if (!ReadFileWithRetry(targetFile_, content, readErr)) {
                LogWarn(
                    "FileWatcher",
                    "Failed to read modified file '" + Logger::WideToUtf8(targetFile_.wstring()) +
                        "': " + readErr
                );
                continue;
            }

            const std::uint64_t newHash = HashBytesFnv1a(content);
            if (!hasLastHash_ || newHash != lastHash_) {
                lastHash_ = newHash;
                hasLastHash_ = true;
                if (onChanged_) {
                    onChanged_(content);
                }
            }
        } else {
            LogError(
                "FileWatcher",
                "WaitForMultipleObjects returned unexpected status " + std::to_string(waitRes) +
                    " (" + Logger::FormatWin32Error(::GetLastError()) + ")."
            );
            break;
        }
    }
}

} // namespace tintide
