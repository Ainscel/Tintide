#pragma once

#include "core/update_logic.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace tintide {

enum class UpdatePhase : std::uint8_t {
    Idle = 0,
    Checking = 1,
    UpToDate = 2,
    UpdateAvailable = 3,
    Downloading = 4,
    Verifying = 5,
    ReadyToInstall = 6,
    LaunchingInstaller = 7,
    Failed = 8
};

struct UpdateStatus {
    UpdatePhase phase = UpdatePhase::Idle;
    bool hasAvailableUpdate = false;
    bool autoLaunchPending = false;
    std::string availableTagName;
    std::string releasePageUrl;
    std::uint64_t downloadedBytes = 0;
    std::uint64_t totalBytes = 0;
    std::wstring detailMessage;
    std::wstring errorMessage;
};

// Asynchronous GitHub Releases updater engine powered by WinHTTP (AUTOMATIC_PROXY)
// and Windows CNG SHA-256 (bcrypt.lib). All network I/O and hashing run on a dedicated
// background worker thread; UI notifications are posted back to hostHwnd via statusMsg.
class Updater {
public:
    Updater() = default;
    ~Updater() { Stop(); }

    Updater(const Updater&) = delete;
    Updater& operator=(const Updater&) = delete;

    // Starts the background worker thread and schedules startup cache cleanup.
    void Start(HWND hostHwnd, UINT statusMsg);

    // Immediately aborts any in-flight WinHTTP call and joins the background thread.
    void Stop();

    // Non-blocking requests (ignored if a check/download is already in flight).
    void CheckForUpdatesAsync(bool isManual);
    void DownloadAndInstallAsync();

    // Must be called on the UI thread (STA COM apartment).
    // Re-verifies the cached installer SHA-256 and launches it via ShellExecuteExW
    // with /SILENT /SUPPRESSMSGBOXES /NORESTART without exiting the running instance.
    void LaunchVerifiedInstaller();

    [[nodiscard]] UpdateStatus CurrentStatus() const;
    [[nodiscard]] bool ConsumeAutoLaunchPending();

private:
    enum class PendingJob : std::uint8_t {
        None = 0,
        CheckAuto = 1,
        CheckManual = 2,
        DownloadAndPrepare = 3
    };

    void WorkerLoop();
    void CleanupStaleUpdateCache();
    void RunCheckJob(bool isManual);
    void RunDownloadAndVerifyJob();

    void NotifyHostWindow() const noexcept;

    HWND hostHwnd_ = nullptr;
    UINT statusMsg_ = 0;

    mutable std::mutex stateMutex_;
    std::condition_variable jobCv_;
    bool running_ = false;
    bool stopRequested_ = false;
    bool busy_ = false;
    PendingJob pendingJob_ = PendingJob::None;

    UpdateStatus status_{};
    std::optional<ReleaseAssetInfo> availableRelease_;
    std::filesystem::path verifiedInstallerPath_;

    // Thread-safe cancellation hook for aborting an in-flight synchronous WinHTTP handle.
    std::mutex abortMutex_;
    void* activeWinHttpHandle_ = nullptr;

    std::thread worker_;
};

} // namespace tintide
