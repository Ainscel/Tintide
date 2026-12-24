#pragma once

#include "core/raii.hpp"
#include "sensors/taskbar_tracker.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace tintide {

struct ProbeResult {
    bool injected = false;
    bool aclVerified = false;
    unsigned long explorerPid = 0;
    long hresult = 0;
    std::filesystem::path tapDllPath;
    std::filesystem::path tapLogPath;
    std::string endpointUsed;
};

struct TaskbarMountRequest {
    TaskbarMetrics metrics{};
    HANDLE sharedSurfaceHandle = nullptr;
};

class TapBridge {
public:
    TapBridge() = default;
    ~TapBridge();

    TapBridge(const TapBridge&) = delete;
    TapBridge& operator=(const TapBridge&) = delete;

    static bool QueryPrimaryTaskbar(TaskbarMetrics& outMetrics);
    static ProbeResult RunReadOnlyProbe(
        const std::filesystem::path& exeDir,
        const wchar_t* initData = nullptr
    );
    static bool CheckAllApplicationPackagesRxAcl(const std::filesystem::path& path);
    static bool EnsureAllApplicationPackagesRxAcl(
        const std::filesystem::path& path,
        bool isDirectory,
        unsigned long* outWin32Error = nullptr
    );
    static std::filesystem::path GetTapLogPath();

    bool MountAll(
        const std::filesystem::path& exeDir,
        const std::vector<TaskbarMountRequest>& requests,
        bool initialVisible = true
    );
    bool SyncSizeAndHealth(std::uint64_t taskbarHwnd, float logicalWidth, float logicalHeight);
    bool UnmountSurface(std::uint64_t taskbarHwnd);
    bool SetVisible(bool visible, std::uint64_t taskbarHwnd = 0);
    bool SetTrayShadow(bool enabled, bool lightTheme, std::uint64_t taskbarHwnd = 0);
    void Detach(bool shutdownTapServer = false);
    static void ShutdownDormantTapIfRunning();

    [[nodiscard]] bool IsConnected() const noexcept { return static_cast<bool>(pipeHandle_); }
    [[nodiscard]] long LastMountHResult() const noexcept { return lastMountHResult_; }
    [[nodiscard]] bool LastAclFixFailed() const noexcept { return lastAclFixFailed_; }

private:
    bool WritePipeMessage(const void* data, std::uint32_t size);

    UniqueHandle pipeHandle_;
    unsigned long connectedExplorerPid_ = 0;
    long lastMountHResult_ = 0;
    bool lastAclFixFailed_ = false;
};

} // namespace tintide
