#pragma once

#include "core/raii.hpp"
#include "sensors/taskbar_tracker.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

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

class TapBridge {
public:
    TapBridge() = default;
    ~TapBridge();

    TapBridge(const TapBridge&) = delete;
    TapBridge& operator=(const TapBridge&) = delete;

    static bool QueryPrimaryTaskbar(TaskbarMetrics& outMetrics);
    static ProbeResult RunReadOnlyProbe(const std::filesystem::path& exeDir);
    static bool CheckAllApplicationPackagesRxAcl(const std::filesystem::path& path);
    static bool EnsureAllApplicationPackagesRxAcl(
        const std::filesystem::path& path,
        bool isDirectory,
        unsigned long* outWin32Error = nullptr
    );
    static std::filesystem::path GetTapLogPath();

    bool Mount(
        const std::filesystem::path& exeDir,
        HANDLE sharedSurfaceHandle,
        const TaskbarMetrics& metrics
    );
    bool SyncSizeAndHealth(float logicalWidth, float logicalHeight);
    bool SetVisible(bool visible);
    bool SetTrayShadow(bool enabled, bool lightTheme);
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
