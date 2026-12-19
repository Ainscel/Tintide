#pragma once

#include "core/raii.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

namespace tintide {

struct TaskbarMetrics {
    HWND hwnd = nullptr;
    unsigned long explorerPid = 0;
    std::uint32_t widthPx = 1920;
    std::uint32_t heightPx = 60;
    std::uint32_t dpi = 120;
    float logicalWidth = 1536.0f;
    float logicalHeight = 48.0f;
};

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
    static std::filesystem::path GetTapLogPath();

    bool Mount(
        const std::filesystem::path& exeDir,
        HANDLE sharedSurfaceHandle,
        const TaskbarMetrics& metrics
    );
    bool SetVisible(bool visible);
    void Detach();

    [[nodiscard]] bool IsConnected() const noexcept { return static_cast<bool>(pipeHandle_); }

private:
    bool WritePipeMessage(const void* data, std::uint32_t size);

    UniqueHandle pipeHandle_;
    unsigned long connectedExplorerPid_ = 0;
};

} // namespace tintide
