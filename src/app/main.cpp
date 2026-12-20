#include "app/config_store.hpp"
#include "app/tap_bridge.hpp"
#include "core/logger.hpp"
#include "core/raii.hpp"
#include "core/snapshot_channel.hpp"
#include "render/d3d_renderer.hpp"
#include "render/shader_watcher.hpp"
#include "sensors/taskbar_tracker.hpp"
#include "sensors/theme_sensor.hpp"
#include "sensors/window_sensor.hpp"
#include "sim/pigment_sim.hpp"
#include "sim/tide_sim.hpp"

#include <Windows.h>
#include <dwmapi.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

namespace {

constexpr wchar_t kHostWindowClass[] = L"TintideHostMessageWindow";
constexpr wchar_t kSingleInstanceMutex[] = L"Local\\Tintide_SingleInstance_Mutex";

constexpr UINT kMsgThemeChanged = WM_APP + 1;
constexpr UINT_PTR kTimerRemount = 1;
constexpr UINT_PTR kTimerSensorCoalesce = 2;
constexpr UINT_PTR kTimerVelocityDecay = 3;
constexpr int kMaxRemountAttempts = 25;

std::atomic<DWORD> gMainThreadId{0};

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_SHUTDOWN_EVENT: {
            const DWORD tid = gMainThreadId.load();
            if (tid != 0) {
                ::PostThreadMessageW(tid, WM_QUIT, 0, 0);
            }
            return TRUE;
        }
        default:
            return FALSE;
    }
}

std::filesystem::path GetExecutableDirectory() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buf).parent_path();
}

std::filesystem::path ResolveDevLogDirectory(const std::filesystem::path& exeDir) {
#ifdef TINTIDE_SOURCE_DIR
    std::error_code ec;
    const std::filesystem::path sourceRoot = tintide::Logger::Utf8ToWide(TINTIDE_SOURCE_DIR);
    if (!sourceRoot.empty() && std::filesystem::exists(sourceRoot, ec)) {
        return sourceRoot / L"logs";
    }
#endif
    return exeDir / L"logs";
}

std::filesystem::path ResolveRiverShaderPath(const std::filesystem::path& exeDir) {
#ifdef TINTIDE_SOURCE_DIR
    std::error_code ec;
    const std::filesystem::path sourceShader =
        std::filesystem::path(tintide::Logger::Utf8ToWide(TINTIDE_SOURCE_DIR)) / L"shaders" / L"river.hlsl";
    if (std::filesystem::exists(sourceShader, ec)) {
        return sourceShader;
    }
#endif
    return exeDir / L"shaders" / L"river.hlsl";
}

struct HostContext {
    std::filesystem::path exeDir;
    UINT taskbarCreatedMsg = 0;

    // UI-thread-owned sensors & state
    tintide::TaskbarTracker taskbarTracker;
    tintide::sensors::ThemeSensor themeSensor;
    tintide::sensors::WindowSensor windowSensor;
    tintide::sensors::DesktopClassification latestClassification{};
    int remountAttemptsRemaining = 0;

    // Thread-safe UI -> Render snapshot bridge (zero contention with GPU Present/DwmFlush)
    tintide::SnapshotChannel snapshotChannel;

    // Render / mount lifecycle state (locked only for GPU draw & rare remount/resize)
    std::mutex renderMutex;
    tintide::RenderFrame lastFrame{};
    tintide::AppConfig lastConfig{};
    tintide::render::D3DRenderer renderer;
    tintide::TapBridge bridge;
};

void PublishCurrentSnapshot(HostContext& ctx) {
    const tintide::TaskbarMetrics& m = ctx.taskbarTracker.CurrentMetrics();
    tintide::DesktopSnapshot snap{};
    snap.hasMaximizedWindow = ctx.latestClassification.hasMaximizedWindow;
    snap.isSuppressed = ctx.latestClassification.isSuppressed;
    snap.systemUsesLightTheme = ctx.themeSensor.IsLightTheme();
    snap.taskbarWidthPx = m.widthPx;
    snap.taskbarHeightPx = m.heightPx;
    snap.dippedWindows = ctx.latestClassification.dippedWindows;
    snap.mouseX = 0.5f;
    snap.mouseEnergy = 0.0f;
    ctx.snapshotChannel.PublishSnapshot(std::move(snap));
}

void ScheduleNonBlockingRemount(HWND hwnd, HostContext& ctx, UINT initialDelayMs) {
    ctx.remountAttemptsRemaining = kMaxRemountAttempts;
    ::SetTimer(hwnd, kTimerRemount, initialDelayMs, nullptr);
}

void HandleTaskbarGeometryRefresh(HWND hwnd, HostContext& ctx, const char* reason) {
    bool sizeOrDpiChanged = false;
    bool explorerChanged = false;
    if (!ctx.taskbarTracker.Refresh(sizeOrDpiChanged, explorerChanged)) {
        return;
    }

    const tintide::TaskbarMetrics& metrics = ctx.taskbarTracker.CurrentMetrics();
    if (explorerChanged) {
        tintide::LogInfo(
            "Main",
            std::string("Explorer/Shell_TrayWnd changed during ") + reason + " — scheduling non-blocking re-mount."
        );
        ScheduleNonBlockingRemount(hwnd, ctx, 200);
        return;
    }

    if (sizeOrDpiChanged) {
        tintide::LogInfo(
            "Main",
            std::string("Taskbar size/DPI changed (") + reason + ") — notifying render thread to resize surface."
        );
        ctx.snapshotChannel.PublishSurfaceSpec(tintide::TaskbarTracker::ToSurfaceSpec(metrics));
    }
    ctx.windowSensor.UpdateTaskbarMetrics(metrics);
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
        tintide::LogInfo("Main", "Received TaskbarCreated broadcast (explorer.exe restarted) — scheduling non-blocking re-mount.");
        ScheduleNonBlockingRemount(hwnd, *ctx, 600);
        return 0;
    }

    if (msg == kMsgThemeChanged) {
        PublishCurrentSnapshot(*ctx);
        return 0;
    }

    if (msg == WM_DISPLAYCHANGE || msg == WM_DPICHANGED) {
        HandleTaskbarGeometryRefresh(hwnd, *ctx, msg == WM_DISPLAYCHANGE ? "WM_DISPLAYCHANGE" : "WM_DPICHANGED");
        return 0;
    }

    if (msg == WM_SETTINGCHANGE) {
        if (ctx->themeSensor.RefreshNow()) {
            PublishCurrentSnapshot(*ctx);
        }
        if (wParam == SPI_SETWORKAREA) {
            HandleTaskbarGeometryRefresh(hwnd, *ctx, "SPI_SETWORKAREA");
        }
        return 0;
    }

    if (msg == WM_TIMER) {
        if (wParam == kTimerSensorCoalesce || wParam == kTimerVelocityDecay) {
            ctx->windowSensor.HandleTimer(wParam);
            return 0;
        }
        if (wParam == kTimerRemount) {
            ::KillTimer(hwnd, kTimerRemount);
            if (ctx->remountAttemptsRemaining <= 0) {
                return 0;
            }

            bool sizeOrDpiChanged = false;
            bool explorerChanged = false;
            if (!ctx->taskbarTracker.Refresh(sizeOrDpiChanged, explorerChanged)) {
                --ctx->remountAttemptsRemaining;
                if (ctx->remountAttemptsRemaining > 0) {
                    ::SetTimer(hwnd, kTimerRemount, 150, nullptr);
                } else {
                    tintide::LogError("Main", "TaskbarCreated re-mount timed out: Shell_TrayWnd not found.");
                }
                return 0;
            }

            ctx->remountAttemptsRemaining = 0;
            const tintide::TaskbarMetrics& metrics = ctx->taskbarTracker.CurrentMetrics();
            ctx->snapshotChannel.PublishSurfaceSpec(tintide::TaskbarTracker::ToSurfaceSpec(metrics));

            bool mounted = false;
            {
                std::lock_guard<std::mutex> lock(ctx->renderMutex);
                ctx->bridge.Detach();
                if (ctx->renderer.RecreateSurface(
                        metrics.widthPx,
                        metrics.heightPx,
                        metrics.logicalWidth,
                        metrics.logicalHeight)) {
                    ctx->renderer.RenderRiver(ctx->lastFrame, ctx->lastConfig);
                    mounted = ctx->bridge.Mount(ctx->exeDir, ctx->renderer.SharedSurfaceHandle(), metrics);
                }
            }

            if (mounted) {
                tintide::LogInfo("Main", "TaskbarCreated automatic non-blocking re-mount SUCCEEDED.");
            } else {
                tintide::LogError("Main", "TaskbarCreated automatic re-mount failed during surface recreate or TapBridge::Mount.");
            }
            ctx->windowSensor.UpdateTaskbarMetrics(metrics);
            return 0;
        }
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    bool probeOnly = false;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg(argv[i]);
        if (arg == L"--probe") {
            probeOnly = true;
        }
    }

    const std::filesystem::path exeDir = GetExecutableDirectory();
    const std::filesystem::path preferredLogDir = ResolveDevLogDirectory(exeDir);
    tintide::Logger::Instance().Initialize(preferredLogDir);

    tintide::LogInfo("Main", "================================================================");
    tintide::LogInfo(
        "Main",
        probeOnly ? "Tintide started in --probe (Step 0A) mode." : "Tintide started in Step 1C live Win11 desktop sensing mode."
    );
    tintide::LogInfo("Main", "Executable dir: " + tintide::Logger::WideToUtf8(exeDir.wstring()));
    tintide::LogInfo("Main", "Host log file : " + tintide::Logger::WideToUtf8(tintide::Logger::Instance().LogFilePath().wstring()));

    tintide::CoInitGuard coInit(COINIT_APARTMENTTHREADED);
    if (!coInit.Succeeded()) {
        tintide::LogWarn("Main", "CoInitializeEx returned: " + tintide::Logger::FormatHResult(coInit.Result()));
    }

    if (probeOnly) {
        const tintide::ProbeResult res = tintide::TapBridge::RunReadOnlyProbe(exeDir);
        std::cout << "[Tintide Step 0A - Read-Only Probe]\n";
        std::cout << "  Host Log : " << tintide::Logger::WideToUtf8(tintide::Logger::Instance().LogFilePath().wstring()) << "\n";
        std::cout << "  TAP  Log : " << tintide::Logger::WideToUtf8(res.tapLogPath.wstring()) << "\n";
        std::cout << "  Result   : " << (res.injected ? "INJECTED (" + res.endpointUsed + ")" : "FAILED (" + tintide::Logger::FormatHResult(res.hresult) + ")") << "\n";
        if (res.injected) {
            std::this_thread::sleep_for(std::chrono::seconds(4));
        }
        tintide::Logger::Instance().Shutdown();
        return res.injected ? 0 : 1;
    }

    // Single-instance guard for live mode
    tintide::UniqueHandle singleInstance(::CreateMutexW(nullptr, TRUE, kSingleInstanceMutex));
    if (!singleInstance || ::GetLastError() == ERROR_ALREADY_EXISTS) {
        tintide::LogWarn("Main", "Another Tintide instance is already running; exiting.");
        std::cout << "[Tintide] Another instance is already running.\n";
        tintide::Logger::Instance().Shutdown();
        return 0;
    }

    gMainThreadId.store(::GetCurrentThreadId());
    ::SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    HostContext ctx{};
    ctx.exeDir = exeDir;
    ctx.taskbarCreatedMsg = ::RegisterWindowMessageW(L"TaskbarCreated");

    if (!ctx.taskbarTracker.Initialize()) {
        tintide::LogError("Main", "Primary taskbar (Shell_TrayWnd) not found.");
        tintide::Logger::Instance().Shutdown();
        return 1;
    }
    const tintide::TaskbarMetrics initialMetrics = ctx.taskbarTracker.CurrentMetrics();
    ctx.snapshotChannel.PublishSurfaceSpec(tintide::TaskbarTracker::ToSurfaceSpec(initialMetrics));

    const std::filesystem::path shaderPath = ResolveRiverShaderPath(exeDir);
    const std::filesystem::path configPath = exeDir / L"config.json";
    tintide::LogInfo("Main", "River shader  : " + tintide::Logger::WideToUtf8(shaderPath.wstring()));
    tintide::LogInfo("Main", "Config file   : " + tintide::Logger::WideToUtf8(configPath.wstring()));

    tintide::ConfigStore configStore;
    configStore.Initialize(configPath);
    const tintide::AppConfig initialConfig = configStore.CurrentConfig();
    ctx.lastConfig = initialConfig;

    // Register a hidden top-level window (NOT HWND_MESSAGE) so it receives TaskbarCreated,
    // WM_DISPLAYCHANGE, WM_SETTINGCHANGE, and sensor timers/posts.
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostWndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kHostWindowClass;
    ::RegisterClassExW(&wc);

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
        wc.hInstance,
        &ctx
    );
    if (hostHwnd == nullptr) {
        tintide::LogError("Main", "CreateWindowExW(host window) failed: " + tintide::Logger::FormatWin32Error(::GetLastError()));
        configStore.Stop();
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    // Start live Win11 sensors on UI main thread before mounting so initial frame matches real desktop.
    ctx.themeSensor.Start(hostHwnd, kMsgThemeChanged);
    ctx.windowSensor.Start(
        hostHwnd,
        kTimerSensorCoalesce,
        kTimerVelocityDecay,
        initialMetrics,
        [&ctx](const tintide::sensors::DesktopClassification& classification) {
            ctx.latestClassification = classification;
            PublishCurrentSnapshot(ctx);
        },
        [hostHwnd, &ctx]() {
            HandleTaskbarGeometryRefresh(hostHwnd, ctx, "Shell_TrayWnd LOCATIONCHANGE");
        }
    );

    if (!ctx.renderer.Initialize(
            initialMetrics.widthPx,
            initialMetrics.heightPx,
            initialMetrics.logicalWidth,
            initialMetrics.logicalHeight,
            shaderPath)) {
        tintide::LogError("Main", "D3DRenderer::Initialize failed; aborting mount.");
        ctx.windowSensor.Stop();
        ctx.themeSensor.Stop();
        ::DestroyWindow(hostHwnd);
        ::UnregisterClassW(kHostWindowClass, wc.hInstance);
        configStore.Stop();
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    // Seed initial simulation frame from live desktop snapshot before mounting.
    tintide::sim::TideSim tideSim;
    tintide::sim::PigmentSim pigmentSim;
    pigmentSim.Reset(initialConfig.colorPreset);

    tintide::DesktopSnapshot initialSnapshot = ctx.snapshotChannel.CurrentSnapshot();
    initialSnapshot.colorPreset = initialConfig.colorPreset;
    {
        tintide::RenderFrame initialFrame{};
        tideSim.Step(1.0f / 60.0f, initialSnapshot, initialConfig, initialFrame);
        pigmentSim.Step(1.0f / 60.0f, initialConfig, initialFrame);
        ctx.lastFrame = initialFrame;
        if (initialSnapshot.isSuppressed) {
            ctx.renderer.RenderClearTransparent();
        } else {
            ctx.renderer.RenderRiver(initialFrame, initialConfig);
        }
    }

    if (!ctx.bridge.Mount(exeDir, ctx.renderer.SharedSurfaceHandle(), initialMetrics)) {
        tintide::LogError("Main", "TapBridge::Mount failed; see logs above.");
        ctx.windowSensor.Stop();
        ctx.themeSensor.Stop();
        ::DestroyWindow(hostHwnd);
        ::UnregisterClassW(kHostWindowClass, wc.hInstance);
        configStore.Stop();
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    tintide::render::ShaderWatcher shaderWatcher;
    shaderWatcher.Start(
        shaderPath,
        [&ctx](std::string_view hlslSource, std::string_view sourceName) {
            return ctx.renderer.ReloadRiverShaderFromSource(hlslSource, sourceName);
        }
    );

    std::cout << "[Tintide Step 1C - Live Win11 Desktop Sensing Active]\n";
    std::cout << "  Taskbar  : " << initialMetrics.widthPx << "x" << initialMetrics.heightPx
              << " px (" << initialMetrics.logicalWidth << "x" << initialMetrics.logicalHeight << " logical @ "
              << (initialMetrics.dpi * 100u / 96u) << "% DPI)\n";
    std::cout << "  Theme    : " << (ctx.themeSensor.IsLightTheme() ? "Light taskbar (dark text)" : "Dark taskbar (white text)") << " (live registry watch)\n";
    std::cout << "  Shader   : " << tintide::Logger::WideToUtf8(shaderPath.wstring()) << " (hot-reload ~0.1s)\n";
    std::cout << "  Config   : " << tintide::Logger::WideToUtf8(configPath.wstring()) << " (hot-reload ~0.1s)\n";
    std::cout << "  Host Log : " << tintide::Logger::WideToUtf8(tintide::Logger::Instance().LogFilePath().wstring()) << "\n";
    std::cout << "  TAP  Log : " << tintide::Logger::WideToUtf8(tintide::TapBridge::GetTapLogPath().wstring()) << "\n";
    std::cout << "  Exit     : Press Ctrl+C to exit cleanly and restore the native Windows 11 taskbar.\n";

    // Dedicated render thread paced by DwmFlush() — UI/sensor message pump never blocks.
    std::jthread renderThread([&ctx, &configStore, &tideSim, &pigmentSim, initialConfig, initialSnapshot](
                                  std::stop_token stopToken) {
        tintide::AppConfig activeConfig = initialConfig;
        std::uint64_t seenConfigGen = 0;
        configStore.PollLatest(seenConfigGen, activeConfig);

        tintide::DesktopSnapshot activeSnapshot = initialSnapshot;
        std::uint64_t seenSnapshotGen = 0;
        ctx.snapshotChannel.PollSnapshot(seenSnapshotGen, activeSnapshot);

        tintide::SurfaceSpec activeSurface{};
        std::uint64_t seenSurfaceGen = 0;
        ctx.snapshotChannel.PollSurfaceSpec(seenSurfaceGen, activeSurface);

        bool wasSuppressed = activeSnapshot.isSuppressed;
        auto lastFrameTime = std::chrono::steady_clock::now();

        while (!stopToken.stop_requested()) {
            const auto now = std::chrono::steady_clock::now();
            const float dt = std::chrono::duration<float>(now - lastFrameTime).count();
            lastFrameTime = now;

            if (configStore.PollLatest(seenConfigGen, activeConfig)) {
                pigmentSim.SetTargetPreset(activeConfig.colorPreset);
            }

            ctx.snapshotChannel.PollSnapshot(seenSnapshotGen, activeSnapshot);
            activeSnapshot.colorPreset = activeConfig.colorPreset;

            if (ctx.snapshotChannel.PollSurfaceSpec(seenSurfaceGen, activeSurface)) {
                std::lock_guard<std::mutex> lock(ctx.renderMutex);
                if (ctx.renderer.IsReady() &&
                    (ctx.renderer.Width() != activeSurface.widthPx ||
                     ctx.renderer.Height() != activeSurface.heightPx)) {
                    ctx.renderer.Resize(
                        activeSurface.widthPx,
                        activeSurface.heightPx,
                        activeSurface.logicalWidth,
                        activeSurface.logicalHeight
                    );
                }
            }

            if (activeSnapshot.isSuppressed) {
                if (!wasSuppressed) {
                    std::lock_guard<std::mutex> lock(ctx.renderMutex);
                    if (ctx.renderer.IsReady()) {
                        ctx.renderer.RenderClearTransparent();
                    }
                    wasSuppressed = true;
                }
            } else {
                wasSuppressed = false;
                tintide::RenderFrame frame{};
                tideSim.Step(dt, activeSnapshot, activeConfig, frame);
                pigmentSim.Step(dt, activeConfig, frame);

                {
                    std::lock_guard<std::mutex> lock(ctx.renderMutex);
                    ctx.lastFrame = frame;
                    ctx.lastConfig = activeConfig;
                    if (ctx.renderer.IsReady()) {
                        ctx.renderer.RenderRiver(frame, activeConfig);
                    }
                }
            }

            const HRESULT hrFlush = ::DwmFlush();
            if (FAILED(hrFlush)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
        }
    });

    // Main UI / sensor message pump
    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    tintide::LogInfo("Main", "Shutdown requested; stopping sensors, watchers, render thread, and detaching TAP.");
    ctx.windowSensor.Stop();
    ctx.themeSensor.Stop();
    shaderWatcher.Stop();
    configStore.Stop();

    renderThread.request_stop();
    if (renderThread.joinable()) {
        renderThread.join();
    }

    {
        std::lock_guard<std::mutex> lock(ctx.renderMutex);
        ctx.bridge.Detach();
        ctx.renderer.FlushDebugMessages();
    }

    ::DestroyWindow(hostHwnd);
    ::UnregisterClassW(kHostWindowClass, wc.hInstance);

    tintide::LogInfo("Main", "Tintide Step 1C exited cleanly.");
    tintide::Logger::Instance().Shutdown();
    return 0;
}
