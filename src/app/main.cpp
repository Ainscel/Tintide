#include "app/config_store.hpp"
#include "app/resource.h"
#include "app/settings_ui.hpp"
#include "app/startup_manager.hpp"
#include "app/tap_bridge.hpp"
#include "app/tray.hpp"
#include "app/updater.hpp"
#include "core/app_paths.hpp"
#include "core/display_recovery.hpp"
#include "core/logger.hpp"
#include "core/raii.hpp"
#include "core/snapshot_channel.hpp"
#include "core/suppression.hpp"
#include "core/tap_contract.hpp"
#include "core/version.hpp"
#include "render/d3d_renderer.hpp"
#include "render/frame_pacer.hpp"
#include "render/shader_watcher.hpp"
#include "sensors/color_sampler.hpp"
#include "sensors/taskbar_tracker.hpp"
#include "sensors/theme_sensor.hpp"
#include "sensors/wallpaper_probe.hpp"
#include "sensors/window_sensor.hpp"
#include "sim/pigment_sim.hpp"
#include "sim/tide_sim.hpp"

#include <Windows.h>
#include <dbt.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace {

constexpr wchar_t kHostWindowClass[] = L"TintideHostMessageWindow";
constexpr wchar_t kSingleInstanceMutex[] = L"Local\\Tintide_SingleInstance_Mutex";

constexpr UINT kMsgThemeChanged = WM_APP + 1;
constexpr UINT kMsgTrayIcon = WM_APP + 2;
constexpr UINT kMsgLiveColorsUpdated = WM_APP + 3;
constexpr UINT kMsgConfigChanged = WM_APP + 4;
constexpr UINT kMsgRenderRecoveryNeeded = WM_APP + 5;
constexpr UINT kMsgShowSettings = WM_APP + 6;
constexpr UINT kMsgQuitRequest = WM_APP + 7;
constexpr UINT kMsgUpdateStatusChanged = WM_APP + 8;

constexpr UINT_PTR kTimerRemount = 1;
constexpr UINT_PTR kTimerSensorCoalesce = 2;
constexpr UINT_PTR kTimerVelocityDecay = 3;
constexpr UINT_PTR kTimerQunsRecheck = 4;
constexpr UINT_PTR kTimerSensorSettle = 5;
constexpr UINT_PTR kTimerGeometrySettle = 6;
constexpr UINT_PTR kTimerRenderRecovery = 7;
constexpr UINT_PTR kTimerAutoUpdateCheck = 8;
constexpr UINT_PTR kTimerIncrementalMount = 9;
constexpr UINT_PTR kTimerTopologyCoalesce = 10;

constexpr int kMaxRemountAttempts = 25;
constexpr int kMaxIncrementalMountAttempts = 15;
constexpr UINT kIncrementalMountRetryMs = 200;
constexpr UINT kQunsRecheckIntervalMs = 400;
constexpr UINT kStartupAutoUpdateDelayMs = 15000;
constexpr UINT kPeriodicAutoUpdateIntervalMs = 12u * 60u * 60u * 1000u;

// Official Windows SDK GUID_CONSOLE_DISPLAY_STATE {6fe69556-704a-47a0-8f24-c28d936fda47}
constexpr GUID kGuidConsoleDisplayState = {
    0x6FE69556u,
    0x704Au,
    0x47A0u,
    {0x8Fu, 0x24u, 0xC2u, 0x8Du, 0x93u, 0x6Fu, 0xDAu, 0x47u}
};

// Official Windows SDK GUID_DEVINTERFACE_MONITOR {e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}
constexpr GUID kGuidDevInterfaceMonitor = {
    0xE6F07B5Fu,
    0xEE97u,
    0x4A90u,
    {0xB0u, 0x76u, 0x33u, 0xF5u, 0x7Bu, 0xF4u, 0xEAu, 0xA7u}
};

// Official Windows SDK GUID_DISPLAY_DEVICE_ARRIVAL {1ca05180-a699-450a-9a0c-de4fbe3ddd89}
constexpr GUID kGuidDisplayDeviceArrival = {
    0x1CA05180u,
    0xA699u,
    0x450Au,
    {0x9Au, 0x0Cu, 0xDEu, 0x4Fu, 0xBEu, 0x3Du, 0xDDu, 0x89u}
};

class UniqueWtsSessionNotify {
public:
    UniqueWtsSessionNotify() noexcept = default;
    ~UniqueWtsSessionNotify() noexcept { Reset(); }

    UniqueWtsSessionNotify(const UniqueWtsSessionNotify&) = delete;
    UniqueWtsSessionNotify& operator=(const UniqueWtsSessionNotify&) = delete;

    bool Register(HWND hwnd) noexcept {
        Reset();
        if (hwnd != nullptr && ::WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION)) {
            hwnd_ = hwnd;
            return true;
        }
        return false;
    }

    void Reset() noexcept {
        if (hwnd_ != nullptr) {
            ::WTSUnRegisterSessionNotification(hwnd_);
            hwnd_ = nullptr;
        }
    }

private:
    HWND hwnd_ = nullptr;
};

std::filesystem::path GetExecutablePath() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return std::filesystem::current_path() / L"Tintide.exe";
    }
    return std::filesystem::path(buf);
}

std::filesystem::path ResolveLogDirectory() {
#ifdef TINTIDE_SOURCE_DIR
    std::error_code ec;
    const std::filesystem::path sourceRoot = tintide::Logger::Utf8ToWide(TINTIDE_SOURCE_DIR);
    if (!sourceRoot.empty() && std::filesystem::exists(sourceRoot, ec)) {
        return sourceRoot / L"logs";
    }
#endif
    return tintide::GetDefaultLogDirectory();
}

std::filesystem::path ResolveConfigPath(const std::filesystem::path& configOverride) {
    if (!configOverride.empty()) {
        std::error_code ec;
        if (configOverride.has_parent_path()) {
            std::filesystem::create_directories(configOverride.parent_path(), ec);
        }
        return configOverride;
    }

    const std::filesystem::path configPath = tintide::GetDefaultConfigPath();
    std::error_code ec;
    std::filesystem::create_directories(configPath.parent_path(), ec);
    return configPath;
}

std::filesystem::path ResolveExternalRiverShaderPath(const std::filesystem::path& shaderOverride) {
    std::error_code ec;
    if (!shaderOverride.empty()) {
        if (std::filesystem::exists(shaderOverride, ec) && !ec) {
            return shaderOverride;
        }
        tintide::LogWarn(
            "Main",
            "Explicit --shader path does not exist: " + tintide::Logger::WideToUtf8(shaderOverride.wstring()) +
                "; falling back to embedded DXBC."
        );
        return {};
    }
#ifdef TINTIDE_SOURCE_DIR
    const std::filesystem::path sourceShader =
        std::filesystem::path(tintide::Logger::Utf8ToWide(TINTIDE_SOURCE_DIR)) / L"shaders" / L"river.hlsl";
    if (std::filesystem::exists(sourceShader, ec) && !ec) {
        return sourceShader;
    }
#endif
    return {};
}

bool IsValidTaskbarMetrics(const tintide::TaskbarMetrics& m) noexcept {
    return m.hwnd != nullptr && m.explorerPid != 0 && m.widthPx > 1 && m.heightPx > 1;
}

DWORD QueryWindowsBuildNumber() {
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) {
        return 0;
    }
    auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"));
    if (rtlGetVersion == nullptr) {
        return 0;
    }
    RTL_OSVERSIONINFOW ver{};
    ver.dwOSVersionInfoSize = sizeof(ver);
    if (rtlGetVersion(&ver) != 0) {
        return 0;
    }
    return ver.dwBuildNumber;
}

void ShowFatalStartupError(const std::wstring& detail, const std::filesystem::path& logDir) {
    std::wstring message = detail;
    if (!logDir.empty()) {
        message += L"\n\n诊断日志目录：\n" + logDir.wstring();
    }
    ::MessageBoxW(nullptr, message.c_str(), L"Tintide 启动失败", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

void OpenConfigFileInEditor(const std::filesystem::path& configPath) {
    const std::wstring pathStr = configPath.wstring();
    const auto res = reinterpret_cast<std::intptr_t>(
        ::ShellExecuteW(nullptr, L"open", pathStr.c_str(), nullptr, nullptr, SW_SHOWNORMAL)
    );
    if (res > 32) {
        tintide::LogInfo("Main", "Opened config file: " + tintide::Logger::WideToUtf8(pathStr));
        return;
    }

    tintide::LogWarn(
        "Main",
        "ShellExecuteW(open config.json) returned " + std::to_string(res) + "; falling back to notepad.exe."
    );
    const std::wstring quoted = L"\"" + pathStr + L"\"";
    const auto fallback = reinterpret_cast<std::intptr_t>(
        ::ShellExecuteW(nullptr, L"open", L"notepad.exe", quoted.c_str(), nullptr, SW_SHOWNORMAL)
    );
    if (fallback <= 32) {
        tintide::LogError(
            "Main",
            "Fallback ShellExecuteW(notepad.exe) failed with code " + std::to_string(fallback) + "."
        );
    }
}

void OpenLogDirectoryInExplorer(const std::filesystem::path& logDir) {
    const std::wstring dirStr = logDir.wstring();
    const auto res = reinterpret_cast<std::intptr_t>(
        ::ShellExecuteW(nullptr, L"open", dirStr.c_str(), nullptr, nullptr, SW_SHOWNORMAL)
    );
    if (res <= 32) {
        tintide::LogError(
            "Main",
            "Failed to open log directory '" + tintide::Logger::WideToUtf8(dirStr) +
                "' (ShellExecuteW=" + std::to_string(res) + ")."
        );
    } else {
        tintide::LogInfo("Main", "Opened log directory: " + tintide::Logger::WideToUtf8(dirStr));
    }
}

void OpenProjectUrlInBrowser(const wchar_t* url) {
    const auto res = reinterpret_cast<std::intptr_t>(
        ::ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL)
    );
    if (res <= 32) {
        tintide::LogError(
            "Main",
            "Failed to open project URL '" + tintide::Logger::WideToUtf8(url) +
                "' (ShellExecuteW=" + std::to_string(res) + ")."
        );
    } else {
        tintide::LogInfo("Main", "Opened project URL in browser: " + tintide::Logger::WideToUtf8(url));
    }
}

struct HostContext {
    std::filesystem::path exePath;
    std::filesystem::path exeDir;
    std::filesystem::path configPath;
    std::filesystem::path logDir;
    HWND hostHwnd = nullptr;
    UINT taskbarCreatedMsg = 0;

    // UI-thread-owned sensors, tray, settings window & suppression state
    tintide::TaskbarTracker taskbarTracker;
    tintide::sensors::ThemeSensor themeSensor;
    tintide::sensors::WindowSensor windowSensor;
    tintide::sensors::ColorSampler colorSampler;
    tintide::ConfigStore* configStore = nullptr;
    tintide::TrayIcon trayIcon;
    tintide::SettingsWindow settingsWindow;
    tintide::Updater updater;
    tintide::UpdateStatus latestUpdateStatus{};
    std::function<void()> onShowSettings;
    std::vector<tintide::sensors::ScreenClassification> latestClassifications;
    tintide::SuppressionFlags suppression{};
    bool anyScreenFullscreenOrQuns = false;
    tintide::GeometrySettleScheduler geometrySettle{};
    tintide::TopologyRefreshCoalescer topologyCoalescer{};
    tintide::RecoveryBackoff recoveryBackoff{};
    bool qunsRecheckTimerArmed = false;
    bool renderRecoveryTimerArmed = false;
    bool autoUpdateTimerArmed = false;
    bool autoUpdateInitialCheckDone = false;
    bool deferredAutoUpdateCheck = false;
    bool updateNotifiedThisLaunch = false;
    int remountAttemptsRemaining = 0;
    std::unordered_set<std::uint64_t> pendingIncrementalMountKeys;
    int incrementalMountAttemptsRemaining = 0;
    bool incrementalMountTimerArmed = false;
    bool topologyCoalesceTimerArmed = false;
    std::string coalescedTopologyReason;
    bool shutdownTapOnExit = false;
    std::atomic<bool> renderRecoveryPending{false};

    // Per-screen live palette bridge (written on ColorSampler MTA thread, read on UI thread)
    struct ScreenLiveColors {
        bool hasWallpaperPalette = false;
        tintide::WallpaperPalette wallpaperPalette{};
        bool hasWindowPalette = false;
        tintide::WindowPalette windowPalette{};
        bool hasSecondaryWindowPalette = false;
        tintide::WindowPalette secondaryWindowPalette{};
    };
    mutable std::mutex liveColorMutex;
    std::unordered_map<std::uint64_t, ScreenLiveColors> liveColorsByScreen;

    // Thread-safe UI -> Render snapshot bridge & adaptive event-sleep pacer
    tintide::SnapshotChannel snapshotChannel;
    tintide::render::FramePacer framePacer;
    std::atomic<std::uint64_t> shaderReloadGen{0};

    mutable std::mutex sleepReasonMutex;
    std::string activeSleepReason = "none";

    // Render / mount lifecycle state (locked only for GPU draw & rare remount/resize)
    struct SavedSurfaceFrame {
        tintide::RenderFrame frame{};
        bool clearedForSleep = false;
    };
    std::mutex renderMutex;
    std::unordered_map<std::uint64_t, SavedSurfaceFrame> lastFrames;
    tintide::AppConfig lastConfig{};
    tintide::render::D3DRenderer renderer;
    tintide::TapBridge bridge;

    [[nodiscard]] std::string CurrentSleepReason() const {
        std::lock_guard<std::mutex> lock(sleepReasonMutex);
        return activeSleepReason;
    }

    void SetSleepReason(std::string reason) {
        std::lock_guard<std::mutex> lock(sleepReasonMutex);
        activeSleepReason = std::move(reason);
    }
};

const tintide::sensors::DesktopClassification* FindScreenClassification(
    const HostContext& ctx,
    std::uint64_t taskbarKey
) noexcept {
    for (const auto& sc : ctx.latestClassifications) {
        if (sc.taskbarKey == taskbarKey) {
            return &sc.classification;
        }
    }
    return nullptr;
}

bool RepaintSavedFramesLocked(
    HostContext& ctx,
    const std::vector<tintide::TaskbarSurfaceSpec>& specs
) {
    std::vector<tintide::render::SurfaceDrawCommand> cmds;
    cmds.reserve(specs.size());
    const bool allowClearOnZero =
        ctx.suppression.IsUserPaused() ||
        !ctx.lastConfig.enableShoreline ||
        ctx.lastConfig.shorelineMaxPx <= 0;

    for (const auto& s : specs) {
        const auto it = ctx.lastFrames.find(s.taskbarKey);
        if (it == ctx.lastFrames.end()) {
            cmds.push_back(tintide::render::SurfaceDrawCommand{
                s.taskbarKey,
                tintide::render::SurfaceDrawAction::ClearTransparent,
                nullptr
            });
            continue;
        }
        const auto& saved = it->second;
        const bool shouldShowClear =
            saved.clearedForSleep ||
            (allowClearOnZero &&
             saved.frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps &&
             saved.frame.maxTide < 0.001f &&
             saved.frame.shorelineSmooth < 0.001f);
        if (shouldShowClear) {
            cmds.push_back(tintide::render::SurfaceDrawCommand{
                s.taskbarKey,
                tintide::render::SurfaceDrawAction::ClearTransparent,
                nullptr
            });
        } else {
            cmds.push_back(tintide::render::SurfaceDrawCommand{
                s.taskbarKey,
                tintide::render::SurfaceDrawAction::RenderRiver,
                &saved.frame
            });
        }
    }
    return ctx.renderer.RenderFrameBatch(cmds, ctx.lastConfig);
}

void UpdateQunsRecheckTimer(HWND hwnd, HostContext& ctx) {
    if (hwnd == nullptr) {
        return;
    }
    const bool needed =
        (ctx.suppression.fullscreenOrQuns || ctx.anyScreenFullscreenOrQuns) &&
        !ctx.suppression.sessionLocked &&
        !ctx.suppression.displayOff &&
        !ctx.suppression.systemSuspended &&
        !ctx.suppression.IsUserPaused();
    if (needed && !ctx.qunsRecheckTimerArmed) {
        if (::SetTimer(hwnd, kTimerQunsRecheck, kQunsRecheckIntervalMs, nullptr) != 0) {
            ctx.qunsRecheckTimerArmed = true;
        }
    } else if (!needed && ctx.qunsRecheckTimerArmed) {
        ::KillTimer(hwnd, kTimerQunsRecheck);
        ctx.qunsRecheckTimerArmed = false;
    }
}

void SyncAutoUpdateTimer(HWND hwnd, HostContext& ctx, bool enabled) {
    if (hwnd == nullptr) {
        return;
    }
    if (enabled) {
        if (!ctx.autoUpdateTimerArmed) {
            const UINT delayMs = ctx.autoUpdateInitialCheckDone
                ? kPeriodicAutoUpdateIntervalMs
                : kStartupAutoUpdateDelayMs;
            if (::SetTimer(hwnd, kTimerAutoUpdateCheck, delayMs, nullptr) != 0) {
                ctx.autoUpdateTimerArmed = true;
                tintide::LogInfo(
                    "Main",
                    "Armed automatic update check timer (delay=" + std::to_string(delayMs) + " ms)."
                );
            } else {
                tintide::LogWarn(
                    "Main",
                    "Failed to arm automatic update check timer: " + tintide::Logger::FormatWin32Error(::GetLastError())
                );
            }
        }
    } else {
        if (ctx.autoUpdateTimerArmed) {
            ::KillTimer(hwnd, kTimerAutoUpdateCheck);
            ctx.autoUpdateTimerArmed = false;
            tintide::LogInfo("Main", "Disarmed automatic update check timer (autoCheckUpdate=false).");
        }
        ctx.deferredAutoUpdateCheck = false;
    }
}

void SyncTrayShadow(HostContext& ctx) {
    if (!ctx.bridge.IsConnected() || ctx.configStore == nullptr) {
        return;
    }
    const tintide::AppConfig cfg = ctx.configStore->CurrentConfig();
    const bool enableShadow = (cfg.trayReadabilityMode == "shadow");
    const bool isLight = ctx.themeSensor.IsLightTheme();
    ctx.bridge.SetTrayShadow(enableShadow, isLight);
}

tintide::sensors::WindowClassifierOptions BuildWindowClassifierOptions(const tintide::AppConfig& cfg) noexcept {
    tintide::sensors::WindowClassifierOptions opts{};
    opts.enableSnapTide = cfg.enableSnapTide;
    opts.enableWindowDipTide = cfg.enableWindowDipTide;
    opts.dipTriggerMode = (cfg.windowDipTriggerMode == "bottom")
        ? tintide::sensors::WindowDipTriggerMode::TaskbarBottom
        : tintide::sensors::WindowDipTriggerMode::TaskbarTop;
    return opts;
}

void SyncColorSamplerRequest(HostContext& ctx, bool forceImmediateWindow = false, bool forceImmediateWallpaper = false) {
    tintide::sensors::ColorSamplerRequest req{};
    const tintide::AppConfig cfg = (ctx.configStore != nullptr)
        ? ctx.configStore->CurrentConfig()
        : ctx.lastConfig;
    const auto& allMetrics = ctx.taskbarTracker.AllMetrics();
    const bool globalFrozen =
        ctx.suppression.sessionLocked ||
        ctx.suppression.displayOff ||
        ctx.suppression.systemSuspended;

    req.liveEnabled = (cfg.colorMode == "live");
    req.isSleeping = globalFrozen || ctx.suppression.IsUserPaused();
    if (cfg.wallpaperSampleMode == "whole") {
        req.wallpaperSampleMode = tintide::sensors::WallpaperSampleMode::Whole;
    } else if (cfg.wallpaperSampleMode == "focal") {
        req.wallpaperSampleMode = tintide::sensors::WallpaperSampleMode::Focal;
    } else {
        req.wallpaperSampleMode = tintide::sensors::WallpaperSampleMode::Taskbar;
    }
    req.windowSampleMode = (cfg.windowSampleMode == "edge")
        ? tintide::sensors::WindowSampleMode::EdgeOnly
        : tintide::sensors::WindowSampleMode::Hybrid;
    req.windowBorderStartPx = cfg.windowBorderStartPx;
    req.colorDebounceLevel = cfg.colorDebounceLevel;
    req.screens.reserve(allMetrics.size());

    for (const auto& m : allMetrics) {
        const std::uint64_t key = m.TaskbarKey();
        const auto* cls = FindScreenClassification(ctx, key);
        tintide::sensors::ScreenColorSamplerRequest screenReq{};
        screenReq.taskbarKey = key;
        screenReq.isPrimary = m.isPrimary;
        screenReq.isSuppressed = globalFrozen || ((cls != nullptr) ? cls->isSuppressed : false);
        screenReq.taskbarGeom = tintide::TaskbarTracker::ToGeometry(m);
        if (cls != nullptr) {
            screenReq.primaryWindow = cls->primaryPigmentTarget;
            screenReq.secondaryWindow = cls->hasDualSplit
                ? cls->secondaryPigmentTarget
                : tintide::sensors::PigmentTargetWindow{};
        }
        req.screens.push_back(std::move(screenReq));
    }

    {
        std::lock_guard<std::mutex> lock(ctx.liveColorMutex);
        for (auto it = ctx.liveColorsByScreen.begin(); it != ctx.liveColorsByScreen.end();) {
            bool stillExists = false;
            for (const auto& m : allMetrics) {
                if (m.TaskbarKey() == it->first) {
                    stillExists = true;
                    break;
                }
            }
            if (!stillExists) {
                it = ctx.liveColorsByScreen.erase(it);
            } else {
                ++it;
            }
        }
    }

    ctx.colorSampler.UpdateRequest(req, forceImmediateWindow, forceImmediateWallpaper);
}

void PublishCurrentSnapshot(HostContext& ctx) {
    const auto& allMetrics = ctx.taskbarTracker.AllMetrics();
    const bool globalDisplayFrozen =
        ctx.suppression.sessionLocked ||
        ctx.suppression.displayOff ||
        ctx.suppression.systemSuspended;
    const bool isUserPaused = ctx.suppression.IsUserPaused();
    const bool isLightTheme = ctx.themeSensor.IsLightTheme();

    std::unordered_map<std::uint64_t, HostContext::ScreenLiveColors> liveColorsCopy;
    {
        std::lock_guard<std::mutex> lock(ctx.liveColorMutex);
        liveColorsCopy = ctx.liveColorsByScreen;
    }

    std::vector<tintide::MonitorSnapshot> monitorSnapshots;
    monitorSnapshots.reserve(allMetrics.size());
    for (const auto& m : allMetrics) {
        const std::uint64_t key = m.TaskbarKey();
        const auto* cls = FindScreenClassification(ctx, key);

        tintide::MonitorSnapshot monSnap{};
        monSnap.taskbarKey = key;
        monSnap.isPrimary = m.isPrimary;

        tintide::DesktopSnapshot& snap = monSnap.snapshot;
        snap.hasMaximizedWindow = (cls != nullptr) ? cls->hasMaximizedWindow : false;
        snap.isSuppressed = globalDisplayFrozen || ((cls != nullptr) ? cls->isSuppressed : false);
        snap.isUserPaused = isUserPaused;
        snap.systemUsesLightTheme = isLightTheme;
        snap.taskbarWidthPx = m.widthPx;
        snap.taskbarHeightPx = m.heightPx;
        if (cls != nullptr) {
            snap.dippedWindows = cls->dippedWindows;
            snap.hasDualSplit = cls->hasDualSplit;
            snap.splitBoundaryX = cls->splitBoundaryX;
        }
        if (const auto colorIt = liveColorsCopy.find(key); colorIt != liveColorsCopy.end()) {
            const auto& colors = colorIt->second;
            snap.hasLiveWallpaperPalette = colors.hasWallpaperPalette;
            snap.liveWallpaperPalette = colors.wallpaperPalette;
            snap.hasLiveWindowPalette = colors.hasWindowPalette;
            snap.liveWindowPalette = colors.windowPalette;
            snap.hasLiveSecondaryWindowPalette = colors.hasSecondaryWindowPalette;
            snap.liveSecondaryWindowPalette = colors.secondaryWindowPalette;
        }
        snap.mouseX = 0.5f;
        snap.mouseEnergy = 0.0f;

        monitorSnapshots.push_back(std::move(monSnap));
    }

    ctx.snapshotChannel.PublishMonitorSnapshots(std::move(monitorSnapshots));
}

void ScheduleNonBlockingRemount(HWND hwnd, HostContext& ctx, UINT initialDelayMs);
void HandleTaskbarGeometryRefresh(
    HWND hwnd,
    HostContext& ctx,
    const char* reason,
    bool verifyTapHealth = false,
    bool resetColorTopology = false
);
void ArmGeometrySettle(HWND hwnd, HostContext& ctx, const char* reason);

void ApplySuppressionUpdate(
    HWND hwnd,
    HostContext& ctx,
    const tintide::SuppressionFlags& nextFlags,
    bool triggerSensorScanOnWake
) {
    const tintide::SuppressionFlags prevFlags = ctx.suppression;
    if (nextFlags == prevFlags) {
        return;
    }

    const bool wasFrozen = prevFlags.IsDisplayFrozen();
    const bool nowFrozen = nextFlags.IsDisplayFrozen();
    const bool wasPaused = prevFlags.IsUserPaused();
    const bool nowPaused = nextFlags.IsUserPaused();
    const bool wokeFromSystemDisplaySleep =
        (prevFlags.sessionLocked && !nextFlags.sessionLocked) ||
        (prevFlags.displayOff && !nextFlags.displayOff) ||
        (prevFlags.systemSuspended && !nextFlags.systemSuspended);
    ctx.suppression = nextFlags;
    ctx.SetSleepReason("frozen: " + ctx.suppression.DescribeFrozenReasons());

    tintide::LogInfo(
        "Main",
        "Suppression state: [" + prevFlags.DescribeReasons() + "] -> [" +
            ctx.suppression.DescribeReasons() + "] (frozen=" + (nowFrozen ? "true" : "false") +
            ", userPaused=" + (nowPaused ? "true" : "false") + ")"
    );

    UpdateQunsRecheckTimer(hwnd, ctx);
    SyncColorSamplerRequest(ctx);
    PublishCurrentSnapshot(ctx);

    const bool wokeFromFreezeOrPause = (wasFrozen && !nowFrozen) || (wasPaused && !nowPaused);
    if (wokeFromSystemDisplaySleep && !nowFrozen) {
        tintide::LogInfo("Main", "System unlock / display-on / resume detected — running taskbar & TAP self-healing check.");
        HandleTaskbarGeometryRefresh(hwnd, ctx, "WAKE_SELF_HEAL", true, true);
        ArmGeometrySettle(hwnd, ctx, "WAKE_SELF_HEAL");
    }
    if (wokeFromFreezeOrPause && triggerSensorScanOnWake) {
        ctx.windowSensor.ScanNow("WAKE");
    }
    if (wasFrozen && !nowFrozen && ctx.deferredAutoUpdateCheck) {
        ctx.deferredAutoUpdateCheck = false;
        const bool autoCheckEnabled = (ctx.configStore != nullptr)
            ? ctx.configStore->CurrentConfig().autoCheckUpdate
            : ctx.lastConfig.autoCheckUpdate;
        if (autoCheckEnabled) {
            tintide::LogInfo("Main", "Resumed from Sleep0Fps freeze; running deferred automatic update check.");
            ctx.updater.CheckForUpdatesAsync(false);
        }
    }
}

const tintide::TaskbarMetrics* FindTaskbarMetrics(
    const std::vector<tintide::TaskbarMetrics>& taskbars,
    std::uint64_t taskbarKey
) noexcept {
    for (const auto& m : taskbars) {
        if (m.TaskbarKey() == taskbarKey) {
            return &m;
        }
    }
    return nullptr;
}

bool RepaintSpecificSurfacesLocked(
    HostContext& ctx,
    const std::vector<std::uint64_t>& clearKeys,
    const std::vector<std::uint64_t>& savedFrameKeys
) {
    if (clearKeys.empty() && savedFrameKeys.empty()) {
        return true;
    }
    std::vector<tintide::render::SurfaceDrawCommand> cmds;
    cmds.reserve(clearKeys.size() + savedFrameKeys.size());
    std::unordered_set<std::uint64_t> scheduled;
    const bool allowClearOnZero =
        ctx.suppression.IsUserPaused() ||
        !ctx.lastConfig.enableShoreline ||
        ctx.lastConfig.shorelineMaxPx <= 0;

    for (std::uint64_t key : clearKeys) {
        if (scheduled.insert(key).second) {
            cmds.push_back(tintide::render::SurfaceDrawCommand{
                key,
                tintide::render::SurfaceDrawAction::ClearTransparent,
                nullptr
            });
        }
    }

    for (std::uint64_t key : savedFrameKeys) {
        if (!scheduled.insert(key).second) {
            continue;
        }
        const auto it = ctx.lastFrames.find(key);
        if (it == ctx.lastFrames.end()) {
            cmds.push_back(tintide::render::SurfaceDrawCommand{
                key,
                tintide::render::SurfaceDrawAction::ClearTransparent,
                nullptr
            });
            continue;
        }
        const auto& saved = it->second;
        const bool shouldShowClear =
            saved.clearedForSleep ||
            (allowClearOnZero &&
             saved.frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps &&
             saved.frame.maxTide < 0.001f &&
             saved.frame.shorelineSmooth < 0.001f);
        if (shouldShowClear) {
            cmds.push_back(tintide::render::SurfaceDrawCommand{
                key,
                tintide::render::SurfaceDrawAction::ClearTransparent,
                nullptr
            });
        } else {
            cmds.push_back(tintide::render::SurfaceDrawCommand{
                key,
                tintide::render::SurfaceDrawAction::RenderRiver,
                &saved.frame
            });
        }
    }

    return ctx.renderer.RenderFrameBatch(cmds, ctx.lastConfig);
}

void CancelIncrementalMountRetry(HWND hwnd, HostContext& ctx) {
    if (hwnd != nullptr && ctx.incrementalMountTimerArmed) {
        ::KillTimer(hwnd, kTimerIncrementalMount);
        ctx.incrementalMountTimerArmed = false;
    }
    ctx.incrementalMountAttemptsRemaining = 0;
    ctx.pendingIncrementalMountKeys.clear();
}

void CancelTopologyCoalesce(HWND hwnd, HostContext& ctx) {
    if (hwnd != nullptr && ctx.topologyCoalesceTimerArmed) {
        ::KillTimer(hwnd, kTimerTopologyCoalesce);
        ctx.topologyCoalesceTimerArmed = false;
    }
    ctx.topologyCoalescer.Cancel();
    ctx.coalescedTopologyReason.clear();
}

void ScheduleCoalescedTopologyRefresh(
    HWND hwnd,
    HostContext& ctx,
    const char* reason,
    bool verifyTapHealth,
    bool resetColorTopology,
    bool armSettleAfter
) {
    if (hwnd == nullptr) {
        return;
    }
    const std::uint64_t nowMs = static_cast<std::uint64_t>(::GetTickCount64());
    const std::uint32_t delayMs = ctx.topologyCoalescer.Enqueue(
        nowMs,
        verifyTapHealth,
        resetColorTopology,
        armSettleAfter
    );
    if (reason != nullptr && reason[0] != '\0') {
        ctx.coalescedTopologyReason = reason;
    }
    if (::SetTimer(hwnd, kTimerTopologyCoalesce, delayMs, nullptr) != 0) {
        ctx.topologyCoalesceTimerArmed = true;
    } else {
        tintide::LogWarn(
            "Main",
            std::string("Failed to arm topology coalesce timer (") + (reason != nullptr ? reason : "unknown") +
                "); falling back to immediate refresh."
        );
        ctx.topologyCoalescer.Cancel();
        ctx.topologyCoalesceTimerArmed = false;
        HandleTaskbarGeometryRefresh(hwnd, ctx, reason, verifyTapHealth, resetColorTopology);
        if (armSettleAfter) {
            ArmGeometrySettle(hwnd, ctx, reason);
        }
    }
}

void PruneStaleScreenState(HostContext& ctx, const std::vector<tintide::TaskbarMetrics>& allMetrics) {
    std::unordered_set<std::uint64_t> activeKeys;
    activeKeys.reserve(allMetrics.size());
    for (const auto& m : allMetrics) {
        activeKeys.insert(m.TaskbarKey());
    }
    {
        std::lock_guard<std::mutex> lock(ctx.liveColorMutex);
        for (auto it = ctx.liveColorsByScreen.begin(); it != ctx.liveColorsByScreen.end();) {
            if (!activeKeys.contains(it->first)) {
                it = ctx.liveColorsByScreen.erase(it);
            } else {
                ++it;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(ctx.renderMutex);
        for (auto it = ctx.lastFrames.begin(); it != ctx.lastFrames.end();) {
            if (!activeKeys.contains(it->first)) {
                it = ctx.lastFrames.erase(it);
            } else {
                ++it;
            }
        }
    }
}

void ArmIncrementalMountRetry(HWND hwnd, HostContext& ctx, bool resetAttempts) {
    if (hwnd == nullptr || ctx.pendingIncrementalMountKeys.empty()) {
        return;
    }
    if (resetAttempts || ctx.incrementalMountAttemptsRemaining <= 0) {
        ctx.incrementalMountAttemptsRemaining = kMaxIncrementalMountAttempts;
    }
    if (!ctx.incrementalMountTimerArmed) {
        if (::SetTimer(hwnd, kTimerIncrementalMount, kIncrementalMountRetryMs, nullptr) != 0) {
            ctx.incrementalMountTimerArmed = true;
        }
    }
}

void QueueNotReadyMounts(
    HWND hwnd,
    HostContext& ctx,
    const std::vector<std::uint64_t>& notReadyKeys,
    const char* reason
) {
    if (notReadyKeys.empty()) {
        return;
    }
    bool anyInserted = false;
    for (std::uint64_t key : notReadyKeys) {
        if (key != 0 && ctx.pendingIncrementalMountKeys.insert(key).second) {
            anyInserted = true;
        }
    }
    if (!ctx.pendingIncrementalMountKeys.empty()) {
        tintide::LogInfo(
            "Main",
            std::string("Queued ") + std::to_string(notReadyKeys.size()) +
                " NotReady taskbar slot(s) after " + reason + " for incremental mount retry."
        );
        ArmIncrementalMountRetry(hwnd, ctx, anyInserted);
    }
}

void ScheduleNonBlockingRemount(HWND hwnd, HostContext& ctx, UINT initialDelayMs) {
    CancelTopologyCoalesce(hwnd, ctx);
    CancelIncrementalMountRetry(hwnd, ctx);
    ctx.remountAttemptsRemaining = kMaxRemountAttempts;
    ::SetTimer(hwnd, kTimerRemount, initialDelayMs, nullptr);
}

void ArmGeometrySettle(HWND hwnd, HostContext& ctx, const char* reason) {
    if (hwnd == nullptr) {
        return;
    }
    const std::uint32_t delayMs = ctx.geometrySettle.Trigger();
    if (::SetTimer(hwnd, kTimerGeometrySettle, delayMs, nullptr) == 0) {
        tintide::LogWarn(
            "Main",
            std::string("Failed to arm geometry settle timer (") + reason + "): " +
                tintide::Logger::FormatWin32Error(::GetLastError())
        );
        ctx.geometrySettle.Cancel();
    }
}

std::vector<tintide::TaskbarMountRequest> BuildMountRequests(
    const std::vector<tintide::TaskbarMetrics>& taskbars,
    const tintide::render::D3DRenderer& renderer
) {
    std::vector<tintide::TaskbarMountRequest> reqs;
    reqs.reserve(taskbars.size());
    for (const auto& m : taskbars) {
        HANDLE surf = renderer.SharedSurfaceHandle(m.TaskbarKey());
        if (surf != nullptr) {
            reqs.push_back(tintide::TaskbarMountRequest{m, surf});
        }
    }
    return reqs;
}

bool MountIncrementalKeys(
    HWND hwnd,
    HostContext& ctx,
    const std::vector<tintide::TaskbarMetrics>& allMetrics,
    const std::vector<std::uint64_t>& candidateKeys,
    const char* reason
) {
    std::vector<std::uint64_t> uniqueKeys;
    uniqueKeys.reserve(candidateKeys.size());
    std::unordered_set<std::uint64_t> seen;
    for (std::uint64_t key : candidateKeys) {
        if (key != 0 && seen.insert(key).second && FindTaskbarMetrics(allMetrics, key) != nullptr) {
            uniqueKeys.push_back(key);
        }
    }
    if (uniqueKeys.empty()) {
        return true;
    }

    const tintide::TapOpStatus rescanStatus = ctx.bridge.RescanSlots();
    if (rescanStatus == tintide::TapOpStatus::PipeDisconnected) {
        tintide::LogWarn(
            "Main",
            std::string("TAP pipe disconnected during RescanSlots (") + reason + ") — scheduling full re-mount."
        );
        ScheduleNonBlockingRemount(hwnd, ctx, 150);
        return false;
    }

    bool anyNotReady = false;
    bool anyNewlyPending = false;
    const bool shadowEnabled = (ctx.configStore != nullptr)
        ? (ctx.configStore->CurrentConfig().trayReadabilityMode == "shadow")
        : false;
    const bool isLightTheme = ctx.themeSensor.IsLightTheme();

    for (std::uint64_t key : uniqueKeys) {
        const tintide::TaskbarMetrics* m = FindTaskbarMetrics(allMetrics, key);
        if (m == nullptr) {
            continue;
        }
        HANDLE surfHandle = nullptr;
        {
            std::lock_guard<std::mutex> lock(ctx.renderMutex);
            surfHandle = ctx.renderer.SharedSurfaceHandle(key);
        }
        if (surfHandle == nullptr) {
            if (ctx.pendingIncrementalMountKeys.insert(key).second) {
                anyNewlyPending = true;
            }
            anyNotReady = true;
            continue;
        }

        const tintide::TapOpStatus mountStatus = ctx.bridge.MountSingleSurface(*m, surfHandle, true);
        if (mountStatus == tintide::TapOpStatus::Ok) {
            ctx.pendingIncrementalMountKeys.erase(key);
            ctx.bridge.SetTrayShadow(shadowEnabled, isLightTheme, key);
        } else if (mountStatus == tintide::TapOpStatus::PipeDisconnected) {
            tintide::LogWarn(
                "Main",
                std::string("TAP pipe disconnected during MountSingleSurface (") + reason + ") — scheduling full re-mount."
            );
            ScheduleNonBlockingRemount(hwnd, ctx, 150);
            return false;
        } else {
            if (ctx.pendingIncrementalMountKeys.insert(key).second) {
                anyNewlyPending = true;
            }
            anyNotReady = true;
        }
    }

    if (anyNotReady) {
        ArmIncrementalMountRetry(hwnd, ctx, anyNewlyPending);
    } else if (ctx.pendingIncrementalMountKeys.empty()) {
        CancelIncrementalMountRetry(hwnd, ctx);
    }
    return true;
}

void AttemptRenderDeviceRecovery(HWND hwnd, HostContext& ctx) {
    if (ctx.renderRecoveryTimerArmed) {
        ::KillTimer(hwnd, kTimerRenderRecovery);
        ctx.renderRecoveryTimerArmed = false;
    }
    CancelTopologyCoalesce(hwnd, ctx);
    CancelIncrementalMountRetry(hwnd, ctx);

    bool sizeOrDpiChanged = false;
    bool explorerChanged = false;
    bool topologyChanged = false;
    if (!ctx.taskbarTracker.Refresh(sizeOrDpiChanged, explorerChanged, topologyChanged)) {
        const auto delayOpt = ctx.recoveryBackoff.NextDelayMs();
        if (delayOpt.has_value()) {
            tintide::LogWarn(
                "Main",
                "Render recovery deferred: Shell_TrayWnd unavailable; retrying in " +
                    std::to_string(*delayOpt) + " ms."
            );
            if (::SetTimer(hwnd, kTimerRenderRecovery, *delayOpt, nullptr) != 0) {
                ctx.renderRecoveryTimerArmed = true;
            }
        } else {
            tintide::LogError("Main", "Render recovery exhausted retries while waiting for Shell_TrayWnd.");
            ctx.renderRecoveryPending.store(false, std::memory_order_release);
        }
        return;
    }

    const tintide::TaskbarMetrics& metrics = ctx.taskbarTracker.CurrentMetrics();
    const auto& allMetrics = ctx.taskbarTracker.AllMetrics();
    const auto allSpecs = tintide::TaskbarTracker::ToSurfaceSpecs(allMetrics);
    ctx.trayIcon.UpdateDpi(metrics.dpi);
    ctx.snapshotChannel.PublishSurfaceSpecs(allSpecs);

    bool recovered = false;
    std::vector<std::uint64_t> notReadyKeys;
    {
        std::lock_guard<std::mutex> lock(ctx.renderMutex);
        ctx.bridge.Detach();
        if (ctx.renderer.RecoverDevice(allSpecs)) {
            RepaintSavedFramesLocked(ctx, allSpecs);
            const auto mountReqs = BuildMountRequests(allMetrics, ctx.renderer);
            recovered = ctx.bridge.MountAll(ctx.exeDir, mountReqs, true, &notReadyKeys);
        }
    }

    if (recovered) {
        ctx.recoveryBackoff.Reset();
        ctx.renderRecoveryPending.store(false, std::memory_order_release);
        PruneStaleScreenState(ctx, allMetrics);
        QueueNotReadyMounts(hwnd, ctx, notReadyKeys, "GPU_RECOVERY");
        ctx.windowSensor.UpdateTaskbars(allMetrics);
        ctx.colorSampler.NotifyDisplayTopologyChanged();
        SyncColorSamplerRequest(ctx, true, true);
        SyncTrayShadow(ctx);
        PublishCurrentSnapshot(ctx);
        ctx.framePacer.Wake();
        ArmGeometrySettle(hwnd, ctx, "GPU_RECOVERY_SETTLE");
        tintide::LogInfo("Main", "GPU device & cross-process surface automatic recovery SUCCEEDED.");
        return;
    }

    const auto delayOpt = ctx.recoveryBackoff.NextDelayMs();
    if (delayOpt.has_value()) {
        tintide::LogWarn(
            "Main",
            "GPU device recovery attempt " + std::to_string(ctx.recoveryBackoff.AttemptCount()) +
                " failed; retrying in " + std::to_string(*delayOpt) + " ms."
        );
        if (::SetTimer(hwnd, kTimerRenderRecovery, *delayOpt, nullptr) != 0) {
            ctx.renderRecoveryTimerArmed = true;
        }
    } else {
        tintide::LogError("Main", "GPU device recovery exhausted maximum retries; stopping automatic recovery loop.");
        ctx.renderRecoveryPending.store(false, std::memory_order_release);
    }
}

void HandleTaskbarGeometryRefresh(
    HWND hwnd,
    HostContext& ctx,
    const char* reason,
    bool verifyTapHealth,
    bool resetColorTopology
) {
    if (ctx.renderRecoveryPending.load(std::memory_order_acquire)) {
        return;
    }

    const auto prevSpecs = tintide::TaskbarTracker::ToSurfaceSpecs(ctx.taskbarTracker.AllMetrics());

    bool sizeOrDpiChanged = false;
    bool explorerChanged = false;
    bool topologyChanged = false;
    bool rectChanged = false;
    bool monitorSwapped = false;
    if (!ctx.taskbarTracker.Refresh(
            sizeOrDpiChanged,
            explorerChanged,
            topologyChanged,
            &rectChanged,
            &monitorSwapped)) {
        return;
    }

    const tintide::TaskbarMetrics& metrics = ctx.taskbarTracker.CurrentMetrics();
    const auto& allMetrics = ctx.taskbarTracker.AllMetrics();
    const auto nextSpecs = tintide::TaskbarTracker::ToSurfaceSpecs(allMetrics);

    const bool pipeHealthy =
        ctx.bridge.IsConnected() &&
        ctx.bridge.ConnectedExplorerPid() == metrics.explorerPid;

    if (explorerChanged || !pipeHealthy) {
        if (ctx.remountAttemptsRemaining > 0 && !pipeHealthy) {
            return;
        }
        tintide::LogInfo(
            "Main",
            std::string(explorerChanged ? "Explorer/Shell_TrayWnd changed" : "TAP pipe disconnected") +
                " during " + reason + " — scheduling non-blocking full re-mount."
        );
        ctx.snapshotChannel.PublishSurfaceSpecs(nextSpecs);
        ScheduleNonBlockingRemount(hwnd, ctx, 200);
        return;
    }

    const tintide::TopologyDiff diff = tintide::ComputeTopologyDiff(prevSpecs, nextSpecs);

    // Drop any pending incremental mount keys whose taskbar no longer exists.
    for (auto it = ctx.pendingIncrementalMountKeys.begin(); it != ctx.pendingIncrementalMountKeys.end();) {
        if (FindTaskbarMetrics(allMetrics, *it) == nullptr) {
            it = ctx.pendingIncrementalMountKeys.erase(it);
        } else {
            ++it;
        }
    }
    if (ctx.pendingIncrementalMountKeys.empty() && ctx.incrementalMountTimerArmed) {
        CancelIncrementalMountRetry(hwnd, ctx);
    }

    if (diff.HasAnyChange()) {
        tintide::LogInfo(
            "Main",
            std::string("Incremental topology reconciliation (") + reason + "): added=" +
                std::to_string(diff.addedKeys.size()) +
                ", removed=" + std::to_string(diff.removedKeys.size()) +
                ", resized=" + std::to_string(diff.resizedOrDpiChangedKeys.size()) +
                ", unchanged=" + std::to_string(diff.unchangedKeys.size()) + "."
        );
    }

    // 1. Unmount removed monitors first (zero interruption to surviving monitors).
    for (std::uint64_t removedKey : diff.removedKeys) {
        ctx.pendingIncrementalMountKeys.erase(removedKey);
        ctx.bridge.UnmountSurface(removedKey);
        if (!ctx.bridge.IsConnected()) {
            tintide::LogWarn(
                "Main",
                std::string("TAP pipe disconnected while unmounting removed taskbar during ") +
                    reason + " — scheduling full re-mount."
            );
            ScheduleNonBlockingRemount(hwnd, ctx, 150);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(ctx.liveColorMutex);
            ctx.liveColorsByScreen.erase(removedKey);
        }
        {
            std::lock_guard<std::mutex> lock(ctx.renderMutex);
            ctx.lastFrames.erase(removedKey);
        }
    }

    // 2. Synchronize D3D11 SwapChains incrementally (only release removed, resize changed, create added).
    std::vector<std::uint64_t> createdKeys;
    bool rendererDeviceLost = false;
    {
        std::lock_guard<std::mutex> lock(ctx.renderMutex);
        if (ctx.renderer.IsReady()) {
            const auto currentRendererSpecs = ctx.renderer.CurrentSurfaceSpecs();
            if (diff.HasAnyChange() || tintide::SurfaceSpecListChanged(currentRendererSpecs, nextSpecs)) {
                if (!ctx.renderer.SyncSurfaces(nextSpecs, createdKeys)) {
                    rendererDeviceLost = ctx.renderer.IsDeviceLost();
                } else if (!createdKeys.empty() || !diff.resizedOrDpiChangedKeys.empty()) {
                    if (!RepaintSpecificSurfacesLocked(ctx, createdKeys, diff.resizedOrDpiChangedKeys)) {
                        rendererDeviceLost = ctx.renderer.IsDeviceLost();
                    }
                }
            }
        } else if (ctx.renderer.IsDeviceLost()) {
            rendererDeviceLost = true;
        }
    }

    if (rendererDeviceLost) {
        if (!ctx.renderRecoveryPending.exchange(true, std::memory_order_acq_rel)) {
            ::PostMessageW(hwnd, kMsgRenderRecoveryNeeded, 0, 0);
        }
        return;
    }

    if (diff.HasAnyChange() || sizeOrDpiChanged) {
        ctx.snapshotChannel.PublishSurfaceSpecs(nextSpecs);
    }

    // 3. Incrementally rescan & mount newly added or pending taskbar slot(s) without touching existing ones.
    std::vector<std::uint64_t> toMountKeys;
    toMountKeys.reserve(diff.addedKeys.size() + createdKeys.size() + ctx.pendingIncrementalMountKeys.size());
    for (std::uint64_t k : diff.addedKeys) {
        toMountKeys.push_back(k);
    }
    for (std::uint64_t k : createdKeys) {
        toMountKeys.push_back(k);
    }
    for (std::uint64_t k : ctx.pendingIncrementalMountKeys) {
        toMountKeys.push_back(k);
    }

    if (!toMountKeys.empty()) {
        if (!MountIncrementalKeys(hwnd, ctx, allMetrics, toMountKeys, reason)) {
            return;
        }
    }

    // 4. Real-time hot sync for resized/DPI-changed screens, primary monitor swap, & optional per-slot health verification.
    const bool primaryOrMonitorSwapped = monitorSwapped || diff.primaryKeyChanged;
    const std::uint64_t primaryKey = metrics.TaskbarKey();
    const bool primarySizeOrDpiChanged =
        sizeOrDpiChanged ||
        primaryOrMonitorSwapped ||
        std::find(
            diff.resizedOrDpiChangedKeys.begin(),
            diff.resizedOrDpiChangedKeys.end(),
            primaryKey
        ) != diff.resizedOrDpiChangedKeys.end();
    if (primarySizeOrDpiChanged) {
        ctx.trayIcon.UpdateDpi(metrics.dpi);
    }

    // On primary/monitor swap, SystemTrayFrame may migrate/rebuild on surviving taskbars even when
    // BackgroundControl stays the same object; run a lightweight RescanSlots if we haven't already.
    if (primaryOrMonitorSwapped && toMountKeys.empty()) {
        tintide::LogInfo(
            "Main",
            std::string("Primary/monitor assignment swap detected (") + reason +
                ") — refreshing TAP tray bindings, shadows, and per-screen colors."
        );
        const tintide::TapOpStatus rescanStatus = ctx.bridge.RescanSlots();
        if (rescanStatus == tintide::TapOpStatus::PipeDisconnected) {
            tintide::LogWarn(
                "Main",
                std::string("TAP pipe disconnected during swap RescanSlots (") + reason + ") — scheduling full re-mount."
            );
            ScheduleNonBlockingRemount(hwnd, ctx, 150);
            return;
        }
    }

    std::unordered_set<std::uint64_t> justMountedSet(toMountKeys.begin(), toMountKeys.end());
    std::vector<std::uint64_t> keysToSync;
    if (verifyTapHealth || primaryOrMonitorSwapped) {
        keysToSync.reserve(allMetrics.size());
        for (const auto& m : allMetrics) {
            const std::uint64_t k = m.TaskbarKey();
            if (!justMountedSet.contains(k) && !ctx.pendingIncrementalMountKeys.contains(k)) {
                keysToSync.push_back(k);
            }
        }
    } else {
        for (std::uint64_t k : diff.resizedOrDpiChangedKeys) {
            if (!justMountedSet.contains(k) && !ctx.pendingIncrementalMountKeys.contains(k)) {
                keysToSync.push_back(k);
            }
        }
    }

    std::vector<std::uint64_t> repairKeys;
    for (std::uint64_t key : keysToSync) {
        const tintide::TaskbarMetrics* m = FindTaskbarMetrics(allMetrics, key);
        if (m == nullptr) {
            continue;
        }
        const tintide::TapOpStatus st = ctx.bridge.SyncSizeAndHealthStatus(key, m->logicalWidth, m->logicalHeight);
        if (st == tintide::TapOpStatus::PipeDisconnected) {
            tintide::LogWarn(
                "Main",
                std::string("TAP pipe disconnected during SyncSize (") + reason + ") — scheduling full re-mount."
            );
            ScheduleNonBlockingRemount(hwnd, ctx, 150);
            return;
        }
        if (st != tintide::TapOpStatus::Ok) {
            repairKeys.push_back(key);
        }
    }

    if (!repairKeys.empty()) {
        tintide::LogWarn(
            "Main",
            "TAP health check flagged " + std::to_string(repairKeys.size()) +
                " slot(s) NotReady during " + reason + " — repairing only affected slot(s) incrementally."
        );
        if (!MountIncrementalKeys(hwnd, ctx, allMetrics, repairKeys, "TAP_SLOT_REPAIR")) {
            return;
        }
    }

    if (primaryOrMonitorSwapped) {
        SyncTrayShadow(ctx);
    }

    // 5. Incrementally update sensors, color sampler, snapshots & wake render thread.
    const bool anyGeometryOrTopologyChange =
        diff.HasAnyChange() || topologyChanged || sizeOrDpiChanged || rectChanged || primaryOrMonitorSwapped;
    if (anyGeometryOrTopologyChange) {
        ctx.windowSensor.UpdateTaskbars(allMetrics);
    }

    if (resetColorTopology || primaryOrMonitorSwapped) {
        ctx.colorSampler.NotifyDisplayTopologyChanged();
        SyncColorSamplerRequest(ctx, primaryOrMonitorSwapped, true);
    } else if (anyGeometryOrTopologyChange) {
        ctx.colorSampler.NotifyVirtualDesktopChanged();
        SyncColorSamplerRequest(ctx, false, true);
    }

    if (anyGeometryOrTopologyChange || !toMountKeys.empty() || !repairKeys.empty()) {
        PublishCurrentSnapshot(ctx);
        ctx.framePacer.Wake();
    }
}

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* ctx = reinterpret_cast<HostContext*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }

    if (ctx == nullptr) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (ctx->taskbarCreatedMsg != 0 && msg == ctx->taskbarCreatedMsg) {
        tintide::LogInfo(
            "Main",
            "Received TaskbarCreated broadcast (explorer.exe restarted) — rebuilding tray icon & scheduling re-mount."
        );
        ctx->trayIcon.Rebuild();
        ScheduleNonBlockingRemount(hwnd, *ctx, 600);
        return 0;
    }

    if (msg == kMsgTrayIcon) {
        ctx->trayIcon.HandleCallbackMessage(wParam, lParam);
        return 0;
    }

    if (msg == kMsgThemeChanged) {
        const bool isLight = ctx->themeSensor.IsLightTheme();
        ctx->trayIcon.SetLightTheme(isLight);
        ctx->settingsWindow.SetLightTheme(isLight);
        SyncTrayShadow(*ctx);
        PublishCurrentSnapshot(*ctx);
        return 0;
    }

    if (msg == kMsgLiveColorsUpdated) {
        PublishCurrentSnapshot(*ctx);
        return 0;
    }

    if (msg == kMsgConfigChanged) {
        SyncColorSamplerRequest(*ctx);
        if (ctx->configStore != nullptr) {
            const tintide::AppConfig latestCfg = ctx->configStore->CurrentConfig();
            ctx->windowSensor.UpdateOptions(BuildWindowClassifierOptions(latestCfg));
            const tintide::LogLevel targetLevel =
                latestCfg.enableVerboseLogs ? tintide::LogLevel::Debug : tintide::LogLevel::Info;
            if (tintide::Logger::Instance().MinLevel() != targetLevel) {
                tintide::Logger::Instance().SetMinLevel(targetLevel);
                tintide::LogInfo(
                    "Main",
                    latestCfg.enableVerboseLogs
                        ? "Verbose diagnostic logging enabled (minLevel=DEBUG)."
                        : "Verbose diagnostic logging disabled (minLevel=INFO)."
                );
            }
            ctx->settingsWindow.SyncExternalConfig(latestCfg);
            SyncTrayShadow(*ctx);
            SyncAutoUpdateTimer(hwnd, *ctx, latestCfg.autoCheckUpdate);

            const bool wantDisabled = !latestCfg.enableRendering;
            if (wantDisabled != ctx->suppression.renderingDisabled) {
                tintide::SuppressionFlags next = ctx->suppression;
                next.renderingDisabled = wantDisabled;
                if (!wantDisabled) {
                    next.userPaused = false;
                }
                ctx->trayIcon.SetPaused(next.IsUserPaused());
                tintide::LogInfo(
                    "Main",
                    wantDisabled
                        ? "Master rendering disabled from settings (pure transparent taskbar mode)."
                        : "Master rendering re-enabled from settings."
                );
                ApplySuppressionUpdate(hwnd, *ctx, next, !next.IsUserPaused());
            }
        }
        return 0;
    }

    if (msg == kMsgUpdateStatusChanged) {
        ctx->latestUpdateStatus = ctx->updater.CurrentStatus();
        const std::wstring updateTagW = ctx->latestUpdateStatus.hasAvailableUpdate
            ? tintide::Logger::Utf8ToWide(ctx->latestUpdateStatus.availableTagName)
            : L"";
        ctx->trayIcon.SetAvailableUpdateVersion(updateTagW);
        ctx->settingsWindow.SyncUpdateStatus(ctx->latestUpdateStatus);

        if (ctx->latestUpdateStatus.phase == tintide::UpdatePhase::UpdateAvailable &&
            ctx->latestUpdateStatus.hasAvailableUpdate &&
            !ctx->latestUpdateStatus.availableTagName.empty()) {
            tintide::AppConfig cfg = (ctx->configStore != nullptr)
                ? ctx->configStore->CurrentConfig()
                : ctx->lastConfig;
            if (tintide::ShouldShowUpdateNotification(
                    cfg.updateNotifyMode,
                    ctx->latestUpdateStatus.hasAvailableUpdate,
                    ctx->latestUpdateStatus.availableTagName,
                    cfg.lastNotifiedUpdateTag,
                    ctx->updateNotifiedThisLaunch)) {
                if (ctx->trayIcon.ShowUpdateNotification(updateTagW)) {
                    ctx->updateNotifiedThisLaunch = true;
                    if (cfg.updateNotifyMode == "once" &&
                        cfg.lastNotifiedUpdateTag != ctx->latestUpdateStatus.availableTagName &&
                        ctx->configStore != nullptr) {
                        cfg.lastNotifiedUpdateTag = ctx->latestUpdateStatus.availableTagName;
                        ctx->configStore->SaveToDisk(cfg);
                        ctx->settingsWindow.SyncExternalConfig(cfg);
                    }
                }
            }
        }

        if (ctx->updater.ConsumeAutoLaunchPending()) {
            ctx->updater.LaunchVerifiedInstaller();
        }
        return 0;
    }

    if (msg == kMsgRenderRecoveryNeeded) {
        tintide::LogWarn("Main", "Received kMsgRenderRecoveryNeeded from render thread; starting GPU recovery.");
        ctx->recoveryBackoff.Reset();
        AttemptRenderDeviceRecovery(hwnd, *ctx);
        return 0;
    }

    if (msg == kMsgShowSettings) {
        tintide::LogInfo("Main", "Received kMsgShowSettings from secondary launch; opening Settings window.");
        if (ctx->onShowSettings) {
            ctx->onShowSettings();
        }
        return 0;
    }

    if (msg == kMsgQuitRequest) {
        const bool shutdownTap = (wParam != 0);
        if (shutdownTap) {
            ctx->shutdownTapOnExit = true;
        }
        tintide::LogInfo(
            "Main",
            std::string("Received kMsgQuitRequest (shutdownTap=") + (shutdownTap ? "true" : "false") +
                "); closing Settings window and requesting clean exit."
        );
        ctx->settingsWindow.Close();
        ::PostQuitMessage(0);
        return 0;
    }

    if (msg == WM_WTSSESSION_CHANGE) {
        tintide::SuppressionFlags next = ctx->suppression;
        switch (wParam) {
            case WTS_SESSION_LOCK:
            case WTS_CONSOLE_DISCONNECT:
            case WTS_REMOTE_DISCONNECT:
                next.sessionLocked = true;
                ApplySuppressionUpdate(hwnd, *ctx, next, false);
                break;
            case WTS_SESSION_UNLOCK:
            case WTS_CONSOLE_CONNECT:
            case WTS_REMOTE_CONNECT:
                next.sessionLocked = false;
                ApplySuppressionUpdate(hwnd, *ctx, next, true);
                break;
            default:
                break;
        }
        return 0;
    }

    if (msg == WM_POWERBROADCAST) {
        tintide::SuppressionFlags next = ctx->suppression;
        if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
            const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
            if (::IsEqualGUID(setting->PowerSetting, kGuidConsoleDisplayState) &&
                setting->DataLength >= sizeof(DWORD)) {
                DWORD displayState = 1;
                std::memcpy(&displayState, setting->Data, sizeof(DWORD));
                next.displayOff = (displayState == 0);
                ApplySuppressionUpdate(hwnd, *ctx, next, !next.displayOff);
            }
        } else if (wParam == PBT_APMSUSPEND) {
            next.systemSuspended = true;
            ApplySuppressionUpdate(hwnd, *ctx, next, false);
        } else if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
            next.systemSuspended = false;
            ApplySuppressionUpdate(hwnd, *ctx, next, true);
        }
        return TRUE;
    }

    if (msg == WM_DEVICECHANGE) {
        if ((wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE) && lParam != 0) {
            const auto* hdr = reinterpret_cast<const DEV_BROADCAST_HDR*>(lParam);
            if (hdr->dbch_devicetype == DBT_DEVTYP_DEVICEINTERFACE) {
                const char* evtLabel = (wParam == DBT_DEVICEARRIVAL)
                    ? "WM_DEVICECHANGE(ARRIVAL)"
                    : "WM_DEVICECHANGE(REMOVE)";
                tintide::LogDebug(
                    "Main",
                    std::string("Queued display ") + evtLabel + " for coalesced topology reconciliation."
                );
                ScheduleCoalescedTopologyRefresh(hwnd, *ctx, evtLabel, true, false, true);
            }
        }
        return TRUE;
    }

    if (msg == WM_DISPLAYCHANGE || msg == WM_DPICHANGED) {
        const char* reason = (msg == WM_DISPLAYCHANGE) ? "WM_DISPLAYCHANGE" : "WM_DPICHANGED";
        ScheduleCoalescedTopologyRefresh(hwnd, *ctx, reason, true, false, true);
        return 0;
    }

    if (msg == WM_SETTINGCHANGE) {
        if (ctx->themeSensor.RefreshNow()) {
            const bool isLight = ctx->themeSensor.IsLightTheme();
            ctx->trayIcon.SetLightTheme(isLight);
            ctx->settingsWindow.SetLightTheme(isLight);
            SyncTrayShadow(*ctx);
            PublishCurrentSnapshot(*ctx);
        }
        bool isTraySettingsChange = false;
        if (lParam != 0) {
            const auto* section = reinterpret_cast<LPCWSTR>(lParam);
            isTraySettingsChange = (::_wcsicmp(section, L"TraySettings") == 0);
        }
        if (wParam == SPI_SETWORKAREA || isTraySettingsChange) {
            const char* reason = isTraySettingsChange ? "WM_SETTINGCHANGE(TraySettings)" : "SPI_SETWORKAREA";
            ScheduleCoalescedTopologyRefresh(hwnd, *ctx, reason, true, false, true);
        }
        if (wParam == SPI_SETDESKWALLPAPER) {
            tintide::LogInfo("Main", "Received SPI_SETDESKWALLPAPER; refreshing static wallpaper sample.");
            ctx->colorSampler.NotifyStaticWallpaperChanged();
        }
        return 0;
    }

    if (msg == WM_QUERYENDSESSION) {
        return TRUE;
    }

    if (msg == WM_ENDSESSION) {
        if (wParam != FALSE) {
            tintide::LogInfo("Main", "Received WM_ENDSESSION; requesting clean shutdown.");
            ctx->settingsWindow.Close();
            ::PostQuitMessage(0);
        }
        return 0;
    }

    if (msg == WM_TIMER) {
        if (wParam == kTimerSensorCoalesce || wParam == kTimerVelocityDecay || wParam == kTimerSensorSettle) {
            ctx->windowSensor.HandleTimer(wParam);
            return 0;
        }
        if (wParam == kTimerQunsRecheck) {
            ctx->windowSensor.ScanNow("QUNS_RECHECK");
            return 0;
        }
        if (wParam == kTimerTopologyCoalesce) {
            ::KillTimer(hwnd, kTimerTopologyCoalesce);
            ctx->topologyCoalesceTimerArmed = false;
            const auto batchOpt = ctx->topologyCoalescer.TakePending();
            if (!batchOpt.has_value()) {
                return 0;
            }
            const std::string reason = ctx->coalescedTopologyReason.empty()
                ? std::string("COALESCED_TOPOLOGY")
                : ctx->coalescedTopologyReason;
            ctx->coalescedTopologyReason.clear();
            if (batchOpt->eventCount > 1u) {
                tintide::LogInfo(
                    "Main",
                    "Coalesced " + std::to_string(batchOpt->eventCount) +
                        " burst display/taskbar events (last=" + reason + ") into a single topology pass."
                );
            }
            HandleTaskbarGeometryRefresh(
                hwnd,
                *ctx,
                reason.c_str(),
                batchOpt->verifyTapHealth,
                batchOpt->resetColorTopology
            );
            if (batchOpt->armSettleAfter &&
                ctx->remountAttemptsRemaining <= 0 &&
                !ctx->renderRecoveryPending.load(std::memory_order_acquire)) {
                ArmGeometrySettle(hwnd, *ctx, reason.c_str());
            }
            return 0;
        }
        if (wParam == kTimerGeometrySettle) {
            ::KillTimer(hwnd, kTimerGeometrySettle);
            const auto nextDelayOpt = ctx->geometrySettle.AdvanceOnTimer();
            HandleTaskbarGeometryRefresh(hwnd, *ctx, "GEOMETRY_SETTLE", true, false);
            if (nextDelayOpt.has_value()) {
                ::SetTimer(hwnd, kTimerGeometrySettle, *nextDelayOpt, nullptr);
            }
            return 0;
        }
        if (wParam == kTimerRenderRecovery) {
            AttemptRenderDeviceRecovery(hwnd, *ctx);
            return 0;
        }
        if (wParam == kTimerAutoUpdateCheck) {
            ::KillTimer(hwnd, kTimerAutoUpdateCheck);
            ctx->autoUpdateTimerArmed = false;
            ctx->autoUpdateInitialCheckDone = true;
            const bool autoCheckEnabled = (ctx->configStore != nullptr)
                ? ctx->configStore->CurrentConfig().autoCheckUpdate
                : ctx->lastConfig.autoCheckUpdate;
            if (autoCheckEnabled) {
                SyncAutoUpdateTimer(hwnd, *ctx, true);
                if (ctx->suppression.IsDisplayFrozen()) {
                    ctx->deferredAutoUpdateCheck = true;
                    tintide::LogInfo(
                        "Main",
                        "Automatic update check deferred because display is frozen (" +
                            ctx->suppression.DescribeFrozenReasons() + ")."
                    );
                } else {
                    ctx->updater.CheckForUpdatesAsync(false);
                }
            }
            return 0;
        }
        if (wParam == kTimerIncrementalMount) {
            ::KillTimer(hwnd, kTimerIncrementalMount);
            ctx->incrementalMountTimerArmed = false;
            if (ctx->pendingIncrementalMountKeys.empty() ||
                ctx->remountAttemptsRemaining > 0 ||
                ctx->renderRecoveryPending.load(std::memory_order_acquire)) {
                ctx->incrementalMountAttemptsRemaining = 0;
                return 0;
            }
            if (ctx->incrementalMountAttemptsRemaining <= 0) {
                tintide::LogWarn(
                    "Main",
                    "Incremental mount retry budget exhausted for " +
                        std::to_string(ctx->pendingIncrementalMountKeys.size()) +
                        " secondary taskbar slot(s); will re-check on next display event."
                );
                ctx->pendingIncrementalMountKeys.clear();
                return 0;
            }
            --ctx->incrementalMountAttemptsRemaining;
            HandleTaskbarGeometryRefresh(hwnd, *ctx, "INCREMENTAL_MOUNT_RETRY", false, false);
            if (!ctx->pendingIncrementalMountKeys.empty() && ctx->incrementalMountAttemptsRemaining > 0) {
                if (::SetTimer(hwnd, kTimerIncrementalMount, kIncrementalMountRetryMs, nullptr) != 0) {
                    ctx->incrementalMountTimerArmed = true;
                }
            } else if (!ctx->pendingIncrementalMountKeys.empty()) {
                tintide::LogWarn(
                    "Main",
                    "Incremental mount retry exhausted for " +
                        std::to_string(ctx->pendingIncrementalMountKeys.size()) +
                        " taskbar slot(s)."
                );
                ctx->pendingIncrementalMountKeys.clear();
            }
            return 0;
        }
        if (wParam == kTimerRemount) {
            ::KillTimer(hwnd, kTimerRemount);
            if (ctx->remountAttemptsRemaining <= 0) {
                return 0;
            }

            bool sizeOrDpiChanged = false;
            bool explorerChanged = false;
            bool topologyChanged = false;
            const bool refreshed = ctx->taskbarTracker.Refresh(sizeOrDpiChanged, explorerChanged, topologyChanged);
            const tintide::TaskbarMetrics& metrics = ctx->taskbarTracker.CurrentMetrics();
            const auto& allMetrics = ctx->taskbarTracker.AllMetrics();
            if (!refreshed || !IsValidTaskbarMetrics(metrics) || allMetrics.empty()) {
                --ctx->remountAttemptsRemaining;
                if (ctx->remountAttemptsRemaining > 0) {
                    ::SetTimer(hwnd, kTimerRemount, 150, nullptr);
                } else {
                    tintide::LogError(
                        "Main",
                        "Automatic non-blocking re-mount timed out: Shell_TrayWnd unavailable or invalid geometry."
                    );
                }
                return 0;
            }

            const auto allSpecs = tintide::TaskbarTracker::ToSurfaceSpecs(allMetrics);
            ctx->snapshotChannel.PublishSurfaceSpecs(allSpecs);

            bool mounted = false;
            bool deviceLostDuringRemount = false;
            std::vector<std::uint64_t> notReadyKeys;
            {
                std::lock_guard<std::mutex> lock(ctx->renderMutex);
                ctx->bridge.Detach();
                if (ctx->renderer.RecreateAllSurfaces(allSpecs)) {
                    RepaintSavedFramesLocked(*ctx, allSpecs);
                    const auto mountReqs = BuildMountRequests(allMetrics, ctx->renderer);
                    mounted = ctx->bridge.MountAll(ctx->exeDir, mountReqs, true, &notReadyKeys);
                } else {
                    deviceLostDuringRemount = ctx->renderer.IsDeviceLost();
                }
            }

            if (deviceLostDuringRemount) {
                ctx->remountAttemptsRemaining = 0;
                tintide::LogWarn("Main", "Remount detected GPU device loss during RecreateAllSurfaces; escalating to GPU recovery.");
                if (!ctx->renderRecoveryPending.exchange(true, std::memory_order_acq_rel)) {
                    ::PostMessageW(hwnd, kMsgRenderRecoveryNeeded, 0, 0);
                }
                return 0;
            }

            if (mounted) {
                ctx->remountAttemptsRemaining = 0;
                PruneStaleScreenState(*ctx, allMetrics);
                QueueNotReadyMounts(hwnd, *ctx, notReadyKeys, "REMOUNT");
                ctx->trayIcon.UpdateDpi(metrics.dpi);
                ctx->trayIcon.Rebuild();
                ctx->windowSensor.UpdateTaskbars(allMetrics);
                ctx->colorSampler.NotifyDisplayTopologyChanged();
                SyncColorSamplerRequest(*ctx, true, true);
                SyncTrayShadow(*ctx);
                PublishCurrentSnapshot(*ctx);
                ctx->framePacer.Wake();
                ArmGeometrySettle(hwnd, *ctx, "REMOUNT_SETTLE");
                tintide::LogInfo("Main", "Automatic non-blocking re-mount SUCCEEDED.");
            } else {
                --ctx->remountAttemptsRemaining;
                if (ctx->remountAttemptsRemaining > 0) {
                    tintide::LogWarn(
                        "Main",
                        "Automatic non-blocking re-mount attempt failed; retrying in 150 ms (" +
                            std::to_string(ctx->remountAttemptsRemaining) + " attempts remaining)."
                    );
                    ::SetTimer(hwnd, kTimerRemount, 150, nullptr);
                } else {
                    tintide::LogError(
                        "Main",
                        "Automatic non-blocking re-mount exhausted all retries; surface recreate or TapBridge::Mount failed."
                    );
                }
            }
            return 0;
        }
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

enum class LaunchMode {
    Normal = 0,
    ProbeTap = 1,
    ProbeWallpaper = 2,
    Quit = 3,
    EnableStartup = 4,
    DisableStartup = 5,
    CleanupAllStartups = 6,
    ProbeRescan = 7
};

struct LaunchOptions {
    LaunchMode mode = LaunchMode::Normal;
    bool autostart = false;
    bool shutdownTap = false;
    std::filesystem::path configOverride;
    std::filesystem::path shaderOverride;
};

LaunchOptions ParseLaunchOptions() {
    LaunchOptions opts{};
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    tintide::UniqueLocalMem argvGuard(argv);
    if (argv == nullptr) {
        return opts;
    }
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--probe-wallpaper") {
            opts.mode = LaunchMode::ProbeWallpaper;
        } else if (arg == L"--probe-rescan") {
            opts.mode = LaunchMode::ProbeRescan;
        } else if (arg == L"--probe") {
            opts.mode = LaunchMode::ProbeTap;
        } else if (arg == L"--quit") {
            opts.mode = LaunchMode::Quit;
        } else if (arg == L"--shutdown-tap") {
            opts.shutdownTap = true;
        } else if (arg == L"--enable-startup") {
            opts.mode = LaunchMode::EnableStartup;
        } else if (arg == L"--disable-startup") {
            opts.mode = LaunchMode::DisableStartup;
        } else if (arg == L"--cleanup-all-startups") {
            opts.mode = LaunchMode::CleanupAllStartups;
        } else if (arg == L"--autostart") {
            opts.autostart = true;
        } else if (arg == L"--config" && i + 1 < argc) {
            opts.configOverride = argv[++i];
        } else if (arg == L"--shader" && i + 1 < argc) {
            opts.shaderOverride = argv[++i];
        }
    }
    return opts;
}

int RunQuitCommand(bool shutdownTap) {
    HWND targetHwnd = ::FindWindowW(kHostWindowClass, nullptr);
    if (targetHwnd == nullptr) {
        tintide::LogInfo("Main", "--quit: no running Tintide instance found in current session.");
        if (shutdownTap) {
            tintide::TapBridge::ShutdownDormantTapIfRunning();
        }
        return 0;
    }

    DWORD targetPid = 0;
    ::GetWindowThreadProcessId(targetHwnd, &targetPid);
    tintide::UniqueHandle procHandle;
    if (targetPid != 0) {
        procHandle.Reset(::OpenProcess(SYNCHRONIZE, FALSE, targetPid));
        if (!procHandle) {
            tintide::LogWarn(
                "Main",
                "--quit: OpenProcess(SYNCHRONIZE, pid=" + std::to_string(targetPid) + ") failed: " +
                    tintide::Logger::FormatWin32Error(::GetLastError())
            );
        }
    }

    tintide::LogInfo(
        "Main",
        "--quit: sending kMsgQuitRequest to PID " + std::to_string(targetPid) +
            " (shutdownTap=" + (shutdownTap ? "true" : "false") + ")."
    );
    if (!::PostMessageW(targetHwnd, kMsgQuitRequest, shutdownTap ? 1u : 0u, 0)) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_INVALID_WINDOW_HANDLE) {
            tintide::LogInfo("Main", "--quit: target host window already closed.");
            return 0;
        }
        tintide::LogError("Main", "--quit: PostMessageW(kMsgQuitRequest) failed: " + tintide::Logger::FormatWin32Error(err));
        return 1;
    }

    if (procHandle) {
        const DWORD waitRc = ::WaitForSingleObject(procHandle.Get(), 5000);
        if (waitRc == WAIT_OBJECT_0) {
            tintide::LogInfo("Main", "--quit: target Tintide process exited cleanly.");
            return 0;
        }
        tintide::LogError(
            "Main",
            "--quit: timed out waiting for target Tintide process (PID " + std::to_string(targetPid) +
                ", waitRc=" + std::to_string(waitRc) + ")."
        );
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!::IsWindow(targetHwnd)) {
            tintide::LogInfo("Main", "--quit: target host window closed.");
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    tintide::LogError("Main", "--quit: timed out waiting for target host window to close.");
    return 1;
}

bool WaitForValidPrimaryTaskbar(tintide::TaskbarTracker& tracker, std::chrono::milliseconds maxWait) {
    tintide::TaskbarMetrics probed{};
    if (tintide::TaskbarTracker::QueryPrimaryTaskbar(probed) && IsValidTaskbarMetrics(probed)) {
        return tracker.Initialize() && IsValidTaskbarMetrics(tracker.CurrentMetrics());
    }

    tintide::LogInfo(
        "Main",
        "Primary taskbar (Shell_TrayWnd) not ready yet; waiting up to " +
            std::to_string(maxWait.count()) + " ms..."
    );
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + maxWait;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (tintide::TaskbarTracker::QueryPrimaryTaskbar(probed) && IsValidTaskbarMetrics(probed)) {
            if (tracker.Initialize() && IsValidTaskbarMetrics(tracker.CurrentMetrics())) {
                const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start
                ).count();
                tintide::LogInfo(
                    "Main",
                    "Primary taskbar became ready after " + std::to_string(waitedMs) + " ms."
                );
                return true;
            }
        }
    }
    return false;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    const LaunchOptions launchOpts = ParseLaunchOptions();
    const bool isProbeMode =
        (launchOpts.mode == LaunchMode::ProbeTap ||
         launchOpts.mode == LaunchMode::ProbeWallpaper ||
         launchOpts.mode == LaunchMode::ProbeRescan);

    if (isProbeMode && ::AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE* dummyOut = nullptr;
        ::freopen_s(&dummyOut, "CONOUT$", "w", stdout);
    }

    const std::filesystem::path exePath = GetExecutablePath();
    const std::filesystem::path exeDir = exePath.parent_path();
    const std::filesystem::path preferredLogDir = ResolveLogDirectory();
    tintide::Logger::Instance().Initialize(preferredLogDir);
    const std::filesystem::path actualLogDir = tintide::Logger::Instance().LogFilePath().parent_path();

    const std::string versionTag =
        std::string("Tintide v") + tintide::kAppVersionUtf8 + " (" + tintide::kBuildConfigName + ")";
    tintide::LogInfo("Main", "================================================================");
    switch (launchOpts.mode) {
        case LaunchMode::ProbeTap:
            tintide::LogInfo("Main", versionTag + " started in --probe mode.");
            break;
        case LaunchMode::ProbeRescan:
            tintide::LogInfo("Main", versionTag + " started in --probe-rescan mode.");
            break;
        case LaunchMode::ProbeWallpaper:
            tintide::LogInfo("Main", versionTag + " started in --probe-wallpaper mode.");
            break;
        case LaunchMode::Quit:
            tintide::LogInfo("Main", versionTag + " started in --quit mode.");
            break;
        case LaunchMode::EnableStartup:
            tintide::LogInfo("Main", versionTag + " started in --enable-startup mode.");
            break;
        case LaunchMode::DisableStartup:
            tintide::LogInfo("Main", versionTag + " started in --disable-startup mode.");
            break;
        case LaunchMode::CleanupAllStartups:
            tintide::LogInfo("Main", versionTag + " started in --cleanup-all-startups mode.");
            break;
        case LaunchMode::Normal:
            tintide::LogInfo(
                "Main",
                versionTag + (launchOpts.autostart ? " started (--autostart)." : " started.")
            );
            break;
    }
    tintide::LogInfo("Main", "Executable dir: " + tintide::Logger::WideToUtf8(exeDir.wstring()));
    tintide::LogInfo("Main", "Host log file : " + tintide::Logger::WideToUtf8(tintide::Logger::Instance().LogFilePath().wstring()));

    tintide::CoInitGuard coInit(COINIT_APARTMENTTHREADED);
    if (!coInit.Succeeded()) {
        tintide::LogWarn("Main", "CoInitializeEx returned: " + tintide::Logger::FormatHResult(coInit.Result()));
    }

    // CLI maintenance & diagnostic modes bypass single-instance mutex so installers/uninstallers
    // never trigger "bring existing Settings window to front".
    if (launchOpts.mode == LaunchMode::Quit) {
        const int rc = RunQuitCommand(launchOpts.shutdownTap);
        tintide::Logger::Instance().Shutdown();
        return rc;
    }

    if (launchOpts.mode == LaunchMode::EnableStartup) {
        const bool ok = tintide::StartupManager::SetEnabled(true, exePath);
        tintide::Logger::Instance().Shutdown();
        return ok ? 0 : 1;
    }

    if (launchOpts.mode == LaunchMode::DisableStartup) {
        const bool ok = tintide::StartupManager::SetEnabled(false, exePath);
        tintide::Logger::Instance().Shutdown();
        return ok ? 0 : 1;
    }

    if (launchOpts.mode == LaunchMode::CleanupAllStartups) {
        const bool ok = tintide::StartupManager::CleanupAllStartups();
        tintide::Logger::Instance().Shutdown();
        return ok ? 0 : 1;
    }

    if (launchOpts.mode == LaunchMode::ProbeWallpaper) {
        const auto summary = tintide::sensors::RunWallpaperAndWgcProbe();
        tintide::Logger::Instance().Shutdown();
        return summary.wgcSupported ? 0 : 1;
    }

    if (launchOpts.mode == LaunchMode::ProbeRescan) {
        tintide::TaskbarMetrics beforeMetrics{};
        tintide::TapBridge::QueryPrimaryTaskbar(beforeMetrics);
        const tintide::ProbeResult res =
            tintide::TapBridge::RunReadOnlyProbe(exeDir, tintide::tap::kProbeRescanInitPrefix);
        std::cout << "[Tintide - TAP Same-Thread Repeated Advise/Unadvise Rescan Probe]\n";
        std::cout << "  Explorer PID (before): " << beforeMetrics.explorerPid << "\n";
        std::cout << "  TAP  Log : " << tintide::Logger::WideToUtf8(res.tapLogPath.wstring()) << "\n";
        std::cout << "  Result   : " << (res.injected ? "INJECTED (" + res.endpointUsed + ")" : "FAILED (" + tintide::Logger::FormatHResult(res.hresult) + ")") << "\n";
        if (res.injected) {
            std::this_thread::sleep_for(std::chrono::seconds(4));
            tintide::TaskbarMetrics afterMetrics{};
            tintide::TapBridge::QueryPrimaryTaskbar(afterMetrics);
            std::cout << "  Explorer PID (after) : " << afterMetrics.explorerPid
                      << ((afterMetrics.explorerPid == beforeMetrics.explorerPid) ? " (UNCHANGED / NO CRASH)\n" : " (CHANGED!)\n");
        }
        tintide::Logger::Instance().Shutdown();
        return res.injected ? 0 : 1;
    }

    if (launchOpts.mode == LaunchMode::ProbeTap) {
        const tintide::ProbeResult res = tintide::TapBridge::RunReadOnlyProbe(exeDir);
        std::cout << "[Tintide - XAML Visual Tree Read-Only Probe]\n";
        std::cout << "  Host Log : " << tintide::Logger::WideToUtf8(tintide::Logger::Instance().LogFilePath().wstring()) << "\n";
        std::cout << "  TAP  Log : " << tintide::Logger::WideToUtf8(res.tapLogPath.wstring()) << "\n";
        std::cout << "  Result   : " << (res.injected ? "INJECTED (" + res.endpointUsed + ")" : "FAILED (" + tintide::Logger::FormatHResult(res.hresult) + ")") << "\n";
        if (res.injected) {
            std::this_thread::sleep_for(std::chrono::seconds(4));
        }
        tintide::Logger::Instance().Shutdown();
        return res.injected ? 0 : 1;
    }

    // Single-instance guard: if already running, bring the existing instance's Settings window to front.
    tintide::UniqueHandle singleInstance(::CreateMutexW(nullptr, TRUE, kSingleInstanceMutex));
    if (!singleInstance || ::GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!launchOpts.autostart) {
            if (HWND existingHwnd = ::FindWindowW(kHostWindowClass, nullptr); existingHwnd != nullptr) {
                DWORD existingPid = 0;
                ::GetWindowThreadProcessId(existingHwnd, &existingPid);
                if (existingPid != 0) {
                    ::AllowSetForegroundWindow(existingPid);
                }
                ::PostMessageW(existingHwnd, kMsgShowSettings, 0, 0);
                tintide::LogInfo("Main", "Another Tintide instance is already running; signaled it to open Settings.");
            } else {
                tintide::LogWarn("Main", "Another Tintide instance is already running (host window not found); exiting.");
            }
        } else {
            tintide::LogInfo("Main", "Another Tintide instance is already running during --autostart; exiting quietly.");
        }
        tintide::Logger::Instance().Shutdown();
        return 0;
    }

    // Pre-flight checks for normal GUI launch (avoid silent disappearance on fatal setup issues).
    const DWORD osBuild = QueryWindowsBuildNumber();
    if (osBuild > 0 && osBuild < 22000) {
        tintide::LogError("Main", "Unsupported Windows version: Build " + std::to_string(osBuild) + " (Windows 11 Build >= 22000 required).");
        if (!launchOpts.autostart) {
            ShowFatalStartupError(
                L"Tintide 仅支持 Windows 11（内部版本 22000 及以上）。\n当前系统内部版本：" + std::to_wstring(osBuild) + L"。",
                actualLogDir
            );
        }
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    {
        std::error_code dllEc;
        const std::filesystem::path tapDllPath = exeDir / tintide::tap::kTapDllFileName;
        if (!std::filesystem::exists(tapDllPath, dllEc)) {
            tintide::LogError("Main", "Required component missing: " + tintide::Logger::WideToUtf8(tapDllPath.wstring()));
            if (!launchOpts.autostart) {
                ShowFatalStartupError(
                    L"未找到必需的组件文件 Tintide.TaskbarTap.dll。\n请尝试重新安装 Tintide 或查看诊断日志排查。",
                    actualLogDir
                );
            }
            tintide::Logger::Instance().Shutdown();
            return 1;
        }
    }

    HostContext ctx{};
    ctx.exePath = exePath;
    ctx.exeDir = exeDir;
    ctx.configPath = ResolveConfigPath(launchOpts.configOverride);
    ctx.logDir = actualLogDir;
    ctx.taskbarCreatedMsg = ::RegisterWindowMessageW(L"TaskbarCreated");

    if (!ctx.framePacer.Initialize()) {
        tintide::LogError("Main", "FramePacer::Initialize failed; aborting.");
        if (!launchOpts.autostart) {
            ShowFatalStartupError(L"初始化帧率调度器失败，请查看日志了解详情。", actualLogDir);
        }
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    ctx.snapshotChannel.SetWakeCallback([&ctx]() {
        ctx.framePacer.Wake();
    });

    // Cold-start Stage A: poll up to 15s for Shell_TrayWnd with valid non-degenerate geometry.
    if (!WaitForValidPrimaryTaskbar(ctx.taskbarTracker, std::chrono::seconds(15))) {
        tintide::LogError("Main", "Primary taskbar (Shell_TrayWnd) not ready after 15s cold-start wait.");
        if (!launchOpts.autostart) {
            ShowFatalStartupError(L"未检测到 Windows 11 主任务栏（Shell_TrayWnd），请确认资源管理器正在运行后重试。", actualLogDir);
        }
        tintide::Logger::Instance().Shutdown();
        return 1;
    }
    const tintide::TaskbarMetrics initialMetrics = ctx.taskbarTracker.CurrentMetrics();
    ctx.snapshotChannel.PublishSurfaceSpec(tintide::TaskbarTracker::ToSurfaceSpec(initialMetrics));

    const std::filesystem::path shaderPath = ResolveExternalRiverShaderPath(launchOpts.shaderOverride);
    if (shaderPath.empty()) {
        tintide::LogInfo("Main", "River shader  : <embedded precompiled DXBC>");
    } else {
        tintide::LogInfo("Main", "River shader  : " + tintide::Logger::WideToUtf8(shaderPath.wstring()) + " (external override)");
    }
    tintide::LogInfo("Main", "Config file   : " + tintide::Logger::WideToUtf8(ctx.configPath.wstring()));

    tintide::ConfigStore configStore;
    ctx.configStore = &configStore;
    HWND hostHwndForConfig = nullptr;
    configStore.SetOnConfigChanged([&ctx, &hostHwndForConfig]() {
        ctx.framePacer.Wake();
        if (hostHwndForConfig != nullptr) {
            ::PostMessageW(hostHwndForConfig, kMsgConfigChanged, 0, 0);
        }
    });
    configStore.Initialize(ctx.configPath);
    const tintide::AppConfig initialConfig = configStore.CurrentConfig();
    ctx.lastConfig = initialConfig;
    tintide::Logger::Instance().SetMinLevel(
        initialConfig.enableVerboseLogs ? tintide::LogLevel::Debug : tintide::LogLevel::Info
    );

    // Hidden top-level window (NOT HWND_MESSAGE) so it receives TaskbarCreated,
    // WM_DISPLAYCHANGE, WM_SETTINGCHANGE, WM_WTSSESSION_CHANGE, WM_POWERBROADCAST, and tray callbacks.
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostWndProc;
    wc.hInstance = hInstance;
    wc.hIcon = static_cast<HICON>(::LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(IDI_TINTIDE_APP),
        IMAGE_ICON,
        ::GetSystemMetrics(SM_CXICON),
        ::GetSystemMetrics(SM_CYICON),
        LR_DEFAULTCOLOR | LR_SHARED
    ));
    wc.hIconSm = static_cast<HICON>(::LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(IDI_TINTIDE_APP),
        IMAGE_ICON,
        ::GetSystemMetrics(SM_CXSMICON),
        ::GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED
    ));
    if (wc.hIcon == nullptr || wc.hIconSm == nullptr) {
        tintide::LogWarn("Main", "LoadImageW(IDI_TINTIDE_APP) returned null: " + tintide::Logger::FormatWin32Error(::GetLastError()));
    }
    wc.lpszClassName = kHostWindowClass;
    if (::RegisterClassExW(&wc) == 0) {
        tintide::LogError("Main", "RegisterClassExW failed: " + tintide::Logger::FormatWin32Error(::GetLastError()));
        configStore.Stop();
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    HWND hostHwnd = ::CreateWindowExW(
        0,
        kHostWindowClass,
        L"TintideHost",
        WS_OVERLAPPED,
        0,
        0,
        0,
        0,
        nullptr,
        nullptr,
        hInstance,
        &ctx
    );
    if (hostHwnd == nullptr) {
        tintide::LogError("Main", "CreateWindowExW(host window) failed: " + tintide::Logger::FormatWin32Error(::GetLastError()));
        ::UnregisterClassW(kHostWindowClass, hInstance);
        configStore.Stop();
        tintide::Logger::Instance().Shutdown();
        return 1;
    }
    hostHwndForConfig = hostHwnd;
    ctx.hostHwnd = hostHwnd;

    // Allow cross-integrity --quit (e.g., elevated installer/uninstaller -> standard user Tintide)
    // and secondary launch Settings activation messages through UIPI.
    {
        CHANGEFILTERSTRUCT filterStruct{};
        filterStruct.cbSize = sizeof(filterStruct);
        if (!::ChangeWindowMessageFilterEx(hostHwnd, kMsgQuitRequest, MSGFLT_ALLOW, &filterStruct)) {
            tintide::LogWarn(
                "Main",
                "ChangeWindowMessageFilterEx(kMsgQuitRequest) failed: " +
                    tintide::Logger::FormatWin32Error(::GetLastError())
            );
        }
        filterStruct.cbSize = sizeof(filterStruct);
        if (!::ChangeWindowMessageFilterEx(hostHwnd, kMsgShowSettings, MSGFLT_ALLOW, &filterStruct)) {
            tintide::LogWarn(
                "Main",
                "ChangeWindowMessageFilterEx(kMsgShowSettings) failed: " +
                    tintide::Logger::FormatWin32Error(::GetLastError())
            );
        }
    }

    // Register lock-screen (WTS) and monitor-off (PowerSetting) system avoidance notifications.
    UniqueWtsSessionNotify wtsNotify;
    if (!wtsNotify.Register(hostHwnd)) {
        tintide::LogWarn(
            "Main",
            "WTSRegisterSessionNotification failed: " + tintide::Logger::FormatWin32Error(::GetLastError())
        );
    } else {
        tintide::LogInfo("Main", "Registered WTS lock/session-switch avoidance notification.");
    }

    tintide::UniquePowerNotify displayPowerNotify(
        ::RegisterPowerSettingNotification(hostHwnd, &kGuidConsoleDisplayState, DEVICE_NOTIFY_WINDOW_HANDLE)
    );
    if (!displayPowerNotify) {
        tintide::LogWarn(
            "Main",
            "RegisterPowerSettingNotification(GUID_CONSOLE_DISPLAY_STATE) failed: " +
                tintide::Logger::FormatWin32Error(::GetLastError())
        );
    } else {
        tintide::LogInfo("Main", "Registered GUID_CONSOLE_DISPLAY_STATE monitor-off avoidance notification.");
    }

    auto registerDisplayInterfaceNotify = [hostHwnd](const GUID& ifaceGuid, const char* label) {
        DEV_BROADCAST_DEVICEINTERFACE_W filter{};
        filter.dbcc_size = sizeof(filter);
        filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        filter.dbcc_classguid = ifaceGuid;
        tintide::UniqueDeviceNotify notify(
            ::RegisterDeviceNotificationW(hostHwnd, &filter, DEVICE_NOTIFY_WINDOW_HANDLE)
        );
        if (!notify) {
            tintide::LogWarn(
                "Main",
                std::string("RegisterDeviceNotificationW(") + label + ") failed: " +
                    tintide::Logger::FormatWin32Error(::GetLastError())
            );
        } else {
            tintide::LogInfo("Main", std::string("Registered ") + label + " hot-plug notification.");
        }
        return notify;
    };

    tintide::UniqueDeviceNotify monitorDeviceNotify =
        registerDisplayInterfaceNotify(kGuidDevInterfaceMonitor, "GUID_DEVINTERFACE_MONITOR");
    tintide::UniqueDeviceNotify displayAdapterNotify =
        registerDisplayInterfaceNotify(kGuidDisplayDeviceArrival, "GUID_DISPLAY_DEVICE_ARRIVAL");

    // Start live Win11 sensors on UI main thread before mounting so initial frame matches real desktop.
    const auto& initialAllMetrics = ctx.taskbarTracker.AllMetrics();
    const auto initialAllSpecs = tintide::TaskbarTracker::ToSurfaceSpecs(initialAllMetrics);
    ctx.snapshotChannel.PublishSurfaceSpecs(initialAllSpecs);

    ctx.themeSensor.Start(hostHwnd, kMsgThemeChanged);
    ctx.windowSensor.UpdateOptions(BuildWindowClassifierOptions(configStore.CurrentConfig()));
    ctx.windowSensor.Start(
        hostHwnd,
        kTimerSensorCoalesce,
        kTimerVelocityDecay,
        kTimerSensorSettle,
        initialAllMetrics,
        [hostHwnd, &ctx](const std::vector<tintide::sensors::ScreenClassification>& classifications) {
            ctx.latestClassifications = classifications;
            std::size_t suppressedCount = 0;
            for (const auto& sc : classifications) {
                if (sc.classification.isSuppressed) {
                    ++suppressedCount;
                }
            }
            const auto summary = tintide::ComputeMultiScreenSuppression(
                ctx.suppression,
                classifications.size(),
                suppressedCount
            );
            ctx.anyScreenFullscreenOrQuns = summary.anyFullscreenOrQuns;

            tintide::SuppressionFlags next = ctx.suppression;
            next.fullscreenOrQuns = !classifications.empty() && (suppressedCount >= classifications.size());
            if (next != ctx.suppression) {
                ApplySuppressionUpdate(hostHwnd, ctx, next, false);
            } else {
                UpdateQunsRecheckTimer(hostHwnd, ctx);
                SyncColorSamplerRequest(ctx);
                PublishCurrentSnapshot(ctx);
            }
        },
        [hostHwnd, &ctx]() {
            ScheduleCoalescedTopologyRefresh(hostHwnd, ctx, "Taskbar WinEvent", false, false, true);
        }
    );

    if (!ctx.renderer.Initialize(initialAllSpecs, shaderPath)) {
        tintide::LogError("Main", "D3DRenderer::Initialize failed; aborting mount.");
        ctx.windowSensor.Stop();
        ctx.themeSensor.Stop();
        displayAdapterNotify.Reset();
        monitorDeviceNotify.Reset();
        displayPowerNotify.Reset();
        wtsNotify.Reset();
        ::DestroyWindow(hostHwnd);
        ::UnregisterClassW(kHostWindowClass, hInstance);
        configStore.Stop();
        if (!launchOpts.autostart) {
            ShowFatalStartupError(
                L"初始化 Direct3D 11 图形渲染器失败。\n请确认显卡驱动正常且支持 Direct3D 11。",
                actualLogDir
            );
        }
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    // Seed initial per-monitor simulation frames from live desktop snapshots before mounting.
    struct MonitorSimState {
        std::uint64_t taskbarKey = 0;
        bool isPrimary = false;
        tintide::sim::TideSim tideSim;
        tintide::sim::PigmentSim pigmentSim;
        tintide::sim::PigmentSim secondaryPigmentSim;
        tintide::RenderFrame lastFrame{};
        bool clearedForSleep = false;
        bool snappedFirstLiveWallpaper = false;

        MonitorSimState(std::uint64_t key, bool primary, std::uint32_t seedOffset, std::string_view preset)
            : taskbarKey(key),
              isPrimary(primary),
              tideSim(0x54696E74u ^ seedOffset),
              pigmentSim(0x5069676Du ^ seedOffset),
              secondaryPigmentSim(0x53656350u ^ seedOffset) {
            pigmentSim.Reset(preset, false);
            secondaryPigmentSim.Reset(preset, false);
        }
    };

    auto seedOffsetForKey = [](std::uint64_t key, bool isPrimary) noexcept -> std::uint32_t {
        if (isPrimary) {
            return 0u;
        }
        const std::uint32_t lo = static_cast<std::uint32_t>(key & 0xFFFFFFFFu);
        const std::uint32_t hi = static_cast<std::uint32_t>((key >> 32) & 0xFFFFFFFFu);
        return (lo ^ (hi * 0x9E3779B9u) ^ 0xA5A55A5Au);
    };

    auto applyPaletteTargets = [](
        MonitorSimState& sim,
        const tintide::DesktopSnapshot& snap,
        const tintide::AppConfig& cfg
    ) {
        if (cfg.colorMode == "live") {
            if (snap.hasLiveWallpaperPalette) {
                if (!sim.snappedFirstLiveWallpaper) {
                    sim.pigmentSim.ResetWallpaperPalette(snap.liveWallpaperPalette);
                    sim.snappedFirstLiveWallpaper = true;
                } else {
                    sim.pigmentSim.SetTargetWallpaperPalette(snap.liveWallpaperPalette);
                }
            } else {
                sim.pigmentSim.SetTargetWallpaperPalette(
                    tintide::ResolvePresetWallpaperPalette(cfg.wallpaperColorPreset)
                );
            }
            if (snap.hasLiveWindowPalette) {
                sim.pigmentSim.SetTargetPalette(snap.liveWindowPalette);
            } else {
                sim.pigmentSim.SetTargetPalette(tintide::ResolvePresetPalette(cfg.colorPreset));
            }
            if (snap.hasDualSplit && snap.hasLiveSecondaryWindowPalette) {
                sim.secondaryPigmentSim.SetTargetPalette(snap.liveSecondaryWindowPalette);
            }
        } else {
            sim.snappedFirstLiveWallpaper = false;
            sim.pigmentSim.SetTargetWallpaperPalette(
                tintide::ResolvePresetWallpaperPalette(cfg.wallpaperColorPreset)
            );
            sim.pigmentSim.SetTargetPalette(tintide::ResolvePresetPalette(cfg.colorPreset));
        }
    };

    std::vector<tintide::MonitorSnapshot> initialSnapshots = ctx.snapshotChannel.CurrentMonitorSnapshots();
    if (initialSnapshots.empty()) {
        PublishCurrentSnapshot(ctx);
        initialSnapshots = ctx.snapshotChannel.CurrentMonitorSnapshots();
    }

    std::unordered_map<std::uint64_t, MonitorSimState> monitorSims;
    {
        std::vector<tintide::render::SurfaceDrawCommand> initCommands;
        initCommands.reserve(initialSnapshots.size());
        for (auto& monSnap : initialSnapshots) {
            monSnap.snapshot.colorPreset = initialConfig.colorPreset;
            auto [it, inserted] = monitorSims.try_emplace(
                monSnap.taskbarKey,
                monSnap.taskbarKey,
                monSnap.isPrimary,
                seedOffsetForKey(monSnap.taskbarKey, monSnap.isPrimary),
                initialConfig.colorPreset
            );
            (void)inserted;
            MonitorSimState& sim = it->second;
            applyPaletteTargets(sim, monSnap.snapshot, initialConfig);

            tintide::RenderFrame initialFrame{};
            sim.tideSim.Step(1.0f / 60.0f, monSnap.snapshot, initialConfig, initialFrame);
            sim.pigmentSim.Step(1.0f / 60.0f, initialConfig, initialFrame);
            const bool initialDualActive =
                (initialConfig.colorMode == "live") &&
                monSnap.snapshot.hasDualSplit &&
                monSnap.snapshot.hasLiveSecondaryWindowPalette;
            sim.secondaryPigmentSim.StepSecondary(
                1.0f / 60.0f,
                initialConfig,
                initialDualActive,
                monSnap.snapshot.splitBoundaryX,
                initialFrame
            );
            sim.lastFrame = initialFrame;
            sim.clearedForSleep = monSnap.snapshot.isSuppressed;

            ctx.lastFrames[monSnap.taskbarKey] = HostContext::SavedSurfaceFrame{
                sim.lastFrame,
                sim.clearedForSleep
            };
            initCommands.push_back(tintide::render::SurfaceDrawCommand{
                monSnap.taskbarKey,
                monSnap.snapshot.isSuppressed
                    ? tintide::render::SurfaceDrawAction::ClearTransparent
                    : tintide::render::SurfaceDrawAction::RenderRiver,
                &sim.lastFrame
            });
        }
        ctx.renderer.RenderFrameBatch(initCommands, initialConfig);
    }

    // Cold-start Stage B: fatal exit only on explicit ACL/permission error; transient mount failures
    // (e.g., Explorer XAML visual tree still booting at logon) proceed into the message pump and retry.
    bool needsInitialRemount = false;
    std::vector<std::uint64_t> initialNotReadyKeys;
    const auto initialMountReqs = BuildMountRequests(initialAllMetrics, ctx.renderer);
    if (!ctx.bridge.MountAll(exeDir, initialMountReqs, true, &initialNotReadyKeys)) {
        const long mountHr = ctx.bridge.LastMountHResult();
        const bool aclIssue = (mountHr == E_ACCESSDENIED) || ctx.bridge.LastAclFixFailed();
        if (aclIssue) {
            tintide::LogError(
                "Main",
                "TapBridge::Mount failed with permission/ACL error (" + tintide::Logger::FormatHResult(mountHr) + "); aborting."
            );
            ctx.windowSensor.Stop();
            ctx.themeSensor.Stop();
            displayAdapterNotify.Reset();
            monitorDeviceNotify.Reset();
            displayPowerNotify.Reset();
            wtsNotify.Reset();
            ::DestroyWindow(hostHwnd);
            ::UnregisterClassW(kHostWindowClass, hInstance);
            configStore.Stop();
            if (!launchOpts.autostart) {
                ShowFatalStartupError(
                    L"无法将任务栏渲染组件挂载到资源管理器（权限不足 / E_ACCESSDENIED）。\n请尝试重新安装 Tintide 或查看诊断日志排查。",
                    actualLogDir
                );
            }
            tintide::Logger::Instance().Shutdown();
            return 1;
        }

        tintide::LogWarn(
            "Main",
            "Initial TapBridge::Mount failed (" + tintide::Logger::FormatHResult(mountHr) +
                "); continuing startup and scheduling non-blocking remount retries."
        );
        needsInitialRemount = true;
    } else {
        SyncTrayShadow(ctx);
    }

    // Apply persisted master rendering switch before starting color sampler & render loop
    ctx.suppression.renderingDisabled = !configStore.CurrentConfig().enableRendering;
    if (ctx.suppression.renderingDisabled) {
        tintide::LogInfo("Main", "Starting in pure transparent taskbar mode (enableRendering=false).");
    }

    // Start live MTA color sampler (per-screen WIC static wallpaper + borderless WGC dynamic wallpaper & active window)
    ctx.colorSampler.Start([hostHwnd, &ctx](const tintide::sensors::LiveColorUpdate& update) {
        if (update.screens.empty()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(ctx.liveColorMutex);
            for (const auto& sc : update.screens) {
                auto& dst = ctx.liveColorsByScreen[sc.taskbarKey];
                if (sc.hasWallpaperPalette) {
                    dst.hasWallpaperPalette = true;
                    dst.wallpaperPalette = sc.wallpaperPalette;
                }
                if (sc.hasWindowPalette) {
                    dst.hasWindowPalette = true;
                    dst.windowPalette = sc.windowPalette;
                }
                if (sc.hasSecondaryWindowPalette) {
                    dst.hasSecondaryWindowPalette = true;
                    dst.secondaryWindowPalette = sc.secondaryWindowPalette;
                }
            }
        }
        ::PostMessageW(hostHwnd, kMsgLiveColorsUpdated, 0, 0);
    });
    SyncColorSamplerRequest(ctx, true, true);

    // Install minimal native system tray icon (left-click -> Settings UI, right-click -> 3-item styled Direct2D menu).
    auto openSettingsUi = [hostHwnd, &ctx, &configStore]() {
        tintide::SettingsUiCallbacks uiCallbacks{};
        uiCallbacks.onLivePreview = [&configStore](const tintide::AppConfig& cfg) {
            configStore.UpdateInMemory(cfg);
        };
        uiCallbacks.onCommitSave = [&configStore](const tintide::AppConfig& cfg) {
            configStore.SaveToDisk(cfg);
        };
        uiCallbacks.onQueryAutoStart = [&ctx]() {
            return tintide::StartupManager::QueryEnabled(ctx.exePath);
        };
        uiCallbacks.onSetAutoStart = [&ctx](bool enabled) {
            return tintide::StartupManager::SetEnabled(enabled, ctx.exePath);
        };
        uiCallbacks.onOpenConfigFile = [&ctx]() {
            OpenConfigFileInEditor(ctx.configPath);
        };
        uiCallbacks.onOpenLogDir = [&ctx]() {
            OpenLogDirectoryInExplorer(ctx.logDir);
        };
        uiCallbacks.onOpenProjectUrl = []() {
            OpenProjectUrlInBrowser(L"https://github.com/Ainscel/Tintide");
        };
        uiCallbacks.onCheckUpdate = [&ctx]() {
            ctx.updater.CheckForUpdatesAsync(true);
        };
        uiCallbacks.onDownloadAndInstallUpdate = [&ctx]() {
            ctx.updater.DownloadAndInstallAsync();
        };
        uiCallbacks.onInstallReadyUpdate = [&ctx]() {
            ctx.updater.LaunchVerifiedInstaller();
        };
        ctx.settingsWindow.ShowOrFocus(
            hostHwnd,
            configStore.CurrentConfig(),
            ctx.themeSensor.IsLightTheme(),
            ctx.latestUpdateStatus,
            std::move(uiCallbacks)
        );
    };
    ctx.onShowSettings = openSettingsUi;

    tintide::TrayCallbacks trayCallbacks{};
    trayCallbacks.onOpenSettings = openSettingsUi;
    trayCallbacks.onOpenUpdateSettings = [&ctx, openSettingsUi]() {
        openSettingsUi();
        ctx.settingsWindow.SelectAboutTab();
    };
    trayCallbacks.onTogglePause = [hostHwnd, &ctx, &configStore]() {
        tintide::SuppressionFlags next = ctx.suppression;
        if (next.IsUserPaused()) {
            next.userPaused = false;
            if (next.renderingDisabled) {
                next.renderingDisabled = false;
                tintide::AppConfig cfg = configStore.CurrentConfig();
                if (!cfg.enableRendering) {
                    cfg.enableRendering = true;
                    configStore.SaveToDisk(cfg);
                    ctx.settingsWindow.SyncExternalConfig(cfg);
                }
            }
            ctx.trayIcon.SetPaused(false);
            tintide::LogInfo("Main", "User resumed Tintide from tray menu.");
            ApplySuppressionUpdate(hostHwnd, ctx, next, true);
        } else {
            next.userPaused = true;
            ctx.trayIcon.SetPaused(true);
            tintide::LogInfo("Main", "User paused Tintide from tray menu.");
            ApplySuppressionUpdate(hostHwnd, ctx, next, false);
        }
    };
    trayCallbacks.onExit = []() {
        tintide::LogInfo("Main", "User clicked Exit from tray menu.");
        ::PostQuitMessage(0);
    };
    ctx.trayIcon.Initialize(
        hostHwnd,
        kMsgTrayIcon,
        initialMetrics.dpi,
        ctx.themeSensor.IsLightTheme(),
        std::move(trayCallbacks)
    );
    if (ctx.suppression.IsUserPaused()) {
        ctx.trayIcon.SetPaused(true);
    }

    ctx.updater.Start(hostHwnd, kMsgUpdateStatusChanged);
    SyncAutoUpdateTimer(hostHwnd, ctx, initialConfig.autoCheckUpdate);

    tintide::render::ShaderWatcher shaderWatcher;
    if (!shaderPath.empty()) {
        shaderWatcher.Start(
            shaderPath,
            [&ctx](std::string_view hlslSource, std::string_view sourceName) {
                const bool ok = ctx.renderer.ReloadRiverShaderFromSource(hlslSource, sourceName);
                if (ok) {
                    ctx.shaderReloadGen.fetch_add(1, std::memory_order_release);
                    ctx.framePacer.Wake();
                }
                return ok;
            }
        );
    }

    // Dedicated render thread driven by 3-tier adaptive FramePacer (60 / 30 / 0 fps event sleep).
    std::jthread renderThread(
        [&ctx,
         &configStore,
         monitorSims = std::move(monitorSims),
         seedOffsetForKey,
         applyPaletteTargets,
         initialConfig,
         initialSnapshots](std::stop_token stopToken) mutable {
        std::atomic<bool> stopFlag{false};
        std::stop_callback stopWake(stopToken, [&ctx, &stopFlag]() {
            stopFlag.store(true, std::memory_order_release);
            ctx.framePacer.Wake();
        });

        tintide::AppConfig activeConfig = initialConfig;
        std::uint64_t seenConfigGen = 0;
        configStore.PollLatest(seenConfigGen, activeConfig);

        std::vector<tintide::MonitorSnapshot> activeSnapshots = initialSnapshots;
        std::uint64_t seenSnapshotGen = 0;
        ctx.snapshotChannel.PollMonitorSnapshots(seenSnapshotGen, activeSnapshots);

        std::vector<tintide::TaskbarSurfaceSpec> activeSurfaces;
        std::uint64_t seenSurfaceGen = 0;
        ctx.snapshotChannel.PollSurfaceSpecs(seenSurfaceGen, activeSurfaces);

        std::uint64_t seenShaderGen = ctx.shaderReloadGen.load(std::memory_order_acquire);

        bool wokeFromSleep = false;
        auto lastFrameTime = std::chrono::steady_clock::now();

        auto findSnapshot = [&activeSnapshots](std::uint64_t key) -> const tintide::MonitorSnapshot* {
            for (const auto& s : activeSnapshots) {
                if (s.taskbarKey == key) {
                    return &s;
                }
            }
            return nullptr;
        };

        while (!stopToken.stop_requested()) {
            const auto frameStart = std::chrono::steady_clock::now();
            float dt = std::chrono::duration<float>(frameStart - lastFrameTime).count();
            lastFrameTime = frameStart;
            if (wokeFromSleep) {
                dt = 1.0f / 60.0f;
                wokeFromSleep = false;
            }

            const bool configUpdated = configStore.PollLatest(seenConfigGen, activeConfig);
            const bool snapshotUpdated = ctx.snapshotChannel.PollMonitorSnapshots(seenSnapshotGen, activeSnapshots);

            // Sync MonitorSimState map with activeSnapshots (create newly added monitors, prune removed ones).
            bool simsTopologyChanged = false;
            for (auto& monSnap : activeSnapshots) {
                monSnap.snapshot.colorPreset = activeConfig.colorPreset;
                auto it = monitorSims.find(monSnap.taskbarKey);
                if (it == monitorSims.end()) {
                    auto [createdIt, inserted] = monitorSims.try_emplace(
                        monSnap.taskbarKey,
                        monSnap.taskbarKey,
                        monSnap.isPrimary,
                        seedOffsetForKey(monSnap.taskbarKey, monSnap.isPrimary),
                        activeConfig.colorPreset
                    );
                    (void)inserted;
                    applyPaletteTargets(createdIt->second, monSnap.snapshot, activeConfig);
                    simsTopologyChanged = true;
                } else {
                    it->second.isPrimary = monSnap.isPrimary;
                    if (configUpdated || snapshotUpdated) {
                        applyPaletteTargets(it->second, monSnap.snapshot, activeConfig);
                    }
                }
            }
            for (auto it = monitorSims.begin(); it != monitorSims.end();) {
                if (findSnapshot(it->first) == nullptr) {
                    it = monitorSims.erase(it);
                    simsTopologyChanged = true;
                } else {
                    ++it;
                }
            }
            (void)simsTopologyChanged;

            auto requestRenderRecovery = [&ctx]() {
                if (!ctx.renderRecoveryPending.exchange(true, std::memory_order_acq_rel)) {
                    if (ctx.hostHwnd != nullptr) {
                        ::PostMessageW(ctx.hostHwnd, kMsgRenderRecoveryNeeded, 0, 0);
                    }
                }
            };

            if (ctx.renderRecoveryPending.load(std::memory_order_acquire)) {
                const auto paceRes = ctx.framePacer.WaitForNextFrame(
                    tintide::FrameRateTier::Sleep0Fps,
                    frameStart,
                    stopFlag,
                    "gpu-recovery-pending"
                );
                if (paceRes == tintide::render::PaceResult::WokenFromSleep) {
                    wokeFromSleep = true;
                    lastFrameTime = std::chrono::steady_clock::now();
                }
                continue;
            }

            if (ctx.snapshotChannel.PollSurfaceSpecs(seenSurfaceGen, activeSurfaces)) {
                std::lock_guard<std::mutex> lock(ctx.renderMutex);
                if (ctx.renderer.IsReady() && !activeSurfaces.empty()) {
                    const auto currentSpecs = ctx.renderer.CurrentSurfaceSpecs();
                    if (tintide::SurfaceSpecListChanged(currentSpecs, activeSurfaces)) {
                        std::vector<std::uint64_t> createdKeys;
                        if (!ctx.renderer.SyncSurfaces(activeSurfaces, createdKeys)) {
                            requestRenderRecovery();
                        } else {
                            // ResizeBuffers clears SwapChain pixels; repaint any frozen monitor once so
                            // exiting fullscreen after a resolution change never flashes a blank taskbar.
                            std::vector<tintide::render::SurfaceDrawCommand> frozenRepaints;
                            for (const auto& spec : activeSurfaces) {
                                const auto* snap = findSnapshot(spec.taskbarKey);
                                auto simIt = monitorSims.find(spec.taskbarKey);
                                if (simIt == monitorSims.end()) {
                                    continue;
                                }
                                if (snap != nullptr && snap->snapshot.isSuppressed) {
                                    frozenRepaints.push_back(tintide::render::SurfaceDrawCommand{
                                        spec.taskbarKey,
                                        simIt->second.clearedForSleep
                                            ? tintide::render::SurfaceDrawAction::ClearTransparent
                                            : tintide::render::SurfaceDrawAction::RenderRiver,
                                        &simIt->second.lastFrame
                                    });
                                } else {
                                    simIt->second.clearedForSleep = false;
                                }
                            }
                            if (!frozenRepaints.empty()) {
                                if (!ctx.renderer.RenderFrameBatch(frozenRepaints, activeConfig) &&
                                    ctx.renderer.IsDeviceLost()) {
                                    requestRenderRecovery();
                                }
                            }
                        }
                    }
                }
            }

            const std::uint64_t curShaderGen = ctx.shaderReloadGen.load(std::memory_order_acquire);
            if (curShaderGen != seenShaderGen) {
                seenShaderGen = curShaderGen;
                for (const auto& monSnap : activeSnapshots) {
                    if (!monSnap.snapshot.isSuppressed && !monSnap.snapshot.isUserPaused) {
                        if (auto it = monitorSims.find(monSnap.taskbarKey); it != monitorSims.end()) {
                            it->second.clearedForSleep = false;
                        }
                    }
                }
            }

            std::vector<tintide::render::SurfaceDrawCommand> drawCommands;
            drawCommands.reserve(activeSnapshots.size());
            std::vector<tintide::FrameRateTier> screenTiers;
            screenTiers.reserve(activeSnapshots.size());

            bool anyDrawAction = false;
            bool allSuppressed = !activeSnapshots.empty();
            bool anyUserPaused = false;

            for (const auto& monSnap : activeSnapshots) {
                auto simIt = monitorSims.find(monSnap.taskbarKey);
                if (simIt == monitorSims.end()) {
                    continue;
                }
                MonitorSimState& sim = simIt->second;
                anyUserPaused = anyUserPaused || monSnap.snapshot.isUserPaused;

                // Per-screen passive display avoidance: freeze this screen's SwapChain & simulation
                // in place at 0 fps without affecting other active monitors.
                if (monSnap.snapshot.isSuppressed) {
                    screenTiers.push_back(tintide::FrameRateTier::Sleep0Fps);
                    drawCommands.push_back(tintide::render::SurfaceDrawCommand{
                        monSnap.taskbarKey,
                        tintide::render::SurfaceDrawAction::Skip,
                        nullptr
                    });
                    continue;
                }

                allSuppressed = false;

                tintide::RenderFrame frame{};
                sim.tideSim.Step(dt, monSnap.snapshot, activeConfig, frame);
                sim.pigmentSim.Step(dt, activeConfig, frame);
                const bool dualSplitActive =
                    (activeConfig.colorMode == "live") &&
                    monSnap.snapshot.hasDualSplit &&
                    monSnap.snapshot.hasLiveSecondaryWindowPalette;
                sim.secondaryPigmentSim.StepSecondary(
                    dt,
                    activeConfig,
                    dualSplitActive,
                    monSnap.snapshot.splitBoundaryX,
                    frame
                );
                sim.lastFrame = frame;
                screenTiers.push_back(frame.targetFpsTier);

                if (frame.targetFpsTier == tintide::FrameRateTier::Sleep0Fps) {
                    if (!sim.clearedForSleep) {
                        drawCommands.push_back(tintide::render::SurfaceDrawCommand{
                            monSnap.taskbarKey,
                            tintide::render::SurfaceDrawAction::ClearTransparent,
                            nullptr
                        });
                        sim.clearedForSleep = true;
                        anyDrawAction = true;
                    } else {
                        drawCommands.push_back(tintide::render::SurfaceDrawCommand{
                            monSnap.taskbarKey,
                            tintide::render::SurfaceDrawAction::Skip,
                            nullptr
                        });
                    }
                } else {
                    sim.clearedForSleep = false;
                    drawCommands.push_back(tintide::render::SurfaceDrawCommand{
                        monSnap.taskbarKey,
                        tintide::render::SurfaceDrawAction::RenderRiver,
                        &sim.lastFrame
                    });
                    anyDrawAction = true;
                }
            }

            if (anyDrawAction) {
                std::lock_guard<std::mutex> lock(ctx.renderMutex);
                ctx.lastConfig = activeConfig;
                for (const auto& [key, sim] : monitorSims) {
                    ctx.lastFrames[key] = HostContext::SavedSurfaceFrame{
                        sim.lastFrame,
                        sim.clearedForSleep
                    };
                }
                if (ctx.renderer.IsReady()) {
                    if (!ctx.renderer.RenderFrameBatch(drawCommands, activeConfig) &&
                        ctx.renderer.IsDeviceLost()) {
                        requestRenderRecovery();
                    }
                }
            }

            const tintide::FrameRateTier effectiveTier = tintide::AggregateFrameRateTiers(screenTiers);
            if (effectiveTier == tintide::FrameRateTier::Sleep0Fps) {
                std::string sleepReason;
                if (allSuppressed) {
                    sleepReason = ctx.CurrentSleepReason();
                } else if (anyUserPaused) {
                    sleepReason = "user-paused";
                } else {
                    sleepReason = "idle-no-shoreline";
                }
                const auto paceRes = ctx.framePacer.WaitForNextFrame(
                    tintide::FrameRateTier::Sleep0Fps,
                    frameStart,
                    stopFlag,
                    sleepReason
                );
                if (paceRes == tintide::render::PaceResult::WokenFromSleep) {
                    wokeFromSleep = true;
                    lastFrameTime = std::chrono::steady_clock::now();
                }
                continue;
            }

            ctx.framePacer.WaitForNextFrame(
                effectiveTier,
                frameStart,
                stopFlag,
                {},
                activeConfig.performanceMode
            );
        }
    });

    if (needsInitialRemount) {
        ScheduleNonBlockingRemount(hostHwnd, ctx, 150);
    } else if (!initialNotReadyKeys.empty()) {
        QueueNotReadyMounts(hostHwnd, ctx, initialNotReadyKeys, "INITIAL_MOUNT");
        ArmGeometrySettle(hostHwnd, ctx, "INITIAL_MOUNT_SETTLE");
    }

    // Main UI / sensor / tray message pump
    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    tintide::LogInfo("Main", "Shutdown requested; stopping tray, sensors, watchers, render thread, and detaching TAP.");
    if (ctx.qunsRecheckTimerArmed) {
        ::KillTimer(hostHwnd, kTimerQunsRecheck);
        ctx.qunsRecheckTimerArmed = false;
    }
    if (ctx.renderRecoveryTimerArmed) {
        ::KillTimer(hostHwnd, kTimerRenderRecovery);
        ctx.renderRecoveryTimerArmed = false;
    }
    ctx.geometrySettle.Cancel();
    ::KillTimer(hostHwnd, kTimerGeometrySettle);
    CancelTopologyCoalesce(hostHwnd, ctx);
    CancelIncrementalMountRetry(hostHwnd, ctx);
    SyncAutoUpdateTimer(hostHwnd, ctx, false);
    ctx.updater.Stop();

    ctx.settingsWindow.Close();
    ctx.trayIcon.Shutdown();
    ctx.colorSampler.Stop();
    ctx.windowSensor.Stop();
    ctx.themeSensor.Stop();
    shaderWatcher.Stop();
    configStore.Stop();

    renderThread.request_stop();
    ctx.framePacer.Wake();
    if (renderThread.joinable()) {
        renderThread.join();
    }

    {
        std::lock_guard<std::mutex> lock(ctx.renderMutex);
        ctx.bridge.Detach(ctx.shutdownTapOnExit);
        ctx.renderer.FlushDebugMessages();
    }

    displayAdapterNotify.Reset();
    monitorDeviceNotify.Reset();
    displayPowerNotify.Reset();
    wtsNotify.Reset();
    ::DestroyWindow(hostHwnd);
    ::UnregisterClassW(kHostWindowClass, hInstance);

    tintide::LogInfo("Main", versionTag + " exited cleanly.");
    tintide::Logger::Instance().Shutdown();
    return 0;
}
