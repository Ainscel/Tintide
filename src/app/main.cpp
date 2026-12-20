#include "app/config_store.hpp"
#include "app/tap_bridge.hpp"
#include "core/logger.hpp"
#include "core/raii.hpp"
#include "render/d3d_renderer.hpp"
#include "render/shader_watcher.hpp"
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
constexpr wchar_t kPersonalizeRegSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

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

bool QuerySystemUsesLightTheme() {
    tintide::UniqueRegKey key;
    const LONG openRes = ::RegOpenKeyExW(
        HKEY_CURRENT_USER,
        kPersonalizeRegSubKey,
        0,
        KEY_READ,
        key.Put()
    );
    if (openRes != ERROR_SUCCESS || !key) {
        tintide::LogWarn(
            "Main",
            "RegOpenKeyExW(Personalize) failed: " +
                tintide::Logger::FormatWin32Error(static_cast<unsigned long>(openRes)) +
                "; defaulting to dark taskbar (white text)."
        );
        return false;
    }

    DWORD value = 0;
    DWORD valueType = 0;
    DWORD valueSize = sizeof(value);
    const LONG queryRes = ::RegQueryValueExW(
        key.Get(),
        L"SystemUsesLightTheme",
        nullptr,
        &valueType,
        reinterpret_cast<LPBYTE>(&value),
        &valueSize
    );
    if (queryRes != ERROR_SUCCESS || valueType != REG_DWORD) {
        tintide::LogWarn(
            "Main",
            "RegQueryValueExW(SystemUsesLightTheme) failed: " +
                tintide::Logger::FormatWin32Error(static_cast<unsigned long>(queryRes)) +
                "; defaulting to dark taskbar (white text)."
        );
        return false;
    }
    return value != 0;
}

tintide::DesktopSnapshot BuildPreviewSnapshot(
    const tintide::AppConfig& config,
    const tintide::TaskbarMetrics& metrics,
    bool autoLightTheme
) {
    tintide::DesktopSnapshot snap{};
    snap.taskbarWidthPx = metrics.widthPx;
    snap.taskbarHeightPx = metrics.heightPx;
    snap.colorPreset = config.colorPreset;
    snap.isSuppressed = false;
    snap.mouseX = 0.5f;
    snap.mouseEnergy = 0.0f;

    if (config.preview.themeMode == "light") {
        snap.systemUsesLightTheme = true;
    } else if (config.preview.themeMode == "dark") {
        snap.systemUsesLightTheme = false;
    } else {
        snap.systemUsesLightTheme = autoLightTheme;
    }

    if (config.preview.mode == "max") {
        snap.hasMaximizedWindow = true;
    } else if (config.preview.mode == "dip") {
        snap.hasMaximizedWindow = false;
        tintide::DippedWindow dip{};
        dip.left = config.preview.dipLeft;
        dip.right = config.preview.dipRight;
        dip.penetrationPx = config.preview.dipDepthPx;
        dip.taskbarHeightPx = metrics.logicalHeight > 1.0f ? metrics.logicalHeight : 48.0f;
        dip.vxNormalized = 0.0f;
        dip.vyPixels = 0.0f;
        snap.dippedWindows.push_back(dip);
    } else {
        // "desktop"
        snap.hasMaximizedWindow = false;
    }

    return snap;
}

struct HostContext {
    std::filesystem::path exeDir;
    UINT taskbarCreatedMsg = 0;
    std::mutex renderMutex;
    tintide::TaskbarMetrics metrics{};
    tintide::RenderFrame lastFrame{};
    tintide::AppConfig lastConfig{};
    tintide::render::D3DRenderer renderer;
    tintide::TapBridge bridge;
    std::atomic<bool> remountRequested{false};
};

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* ctx = reinterpret_cast<HostContext*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    if (ctx != nullptr && ctx->taskbarCreatedMsg != 0 && msg == ctx->taskbarCreatedMsg) {
        tintide::LogInfo("Main", "Received TaskbarCreated broadcast (explorer.exe restarted) — scheduling re-mount.");
        ctx->remountRequested.store(true);
        ::SetTimer(hwnd, 1, 600, nullptr);
        return 0;
    }
    if (ctx != nullptr && msg == WM_TIMER && wParam == 1) {
        ::KillTimer(hwnd, 1);
        if (ctx->remountRequested.exchange(false)) {
            tintide::TaskbarMetrics metrics{};
            bool found = false;
            for (int attempt = 0; attempt < 25; ++attempt) {
                if (tintide::TapBridge::QueryPrimaryTaskbar(metrics)) {
                    found = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
            if (!found) {
                tintide::LogError("Main", "TaskbarCreated re-mount failed: Shell_TrayWnd not found.");
                return 0;
            }
            std::lock_guard<std::mutex> lock(ctx->renderMutex);
            ctx->metrics = metrics;
            ctx->bridge.Detach();
            if (ctx->renderer.RecreateSurface(
                    metrics.widthPx,
                    metrics.heightPx,
                    metrics.logicalWidth,
                    metrics.logicalHeight)) {
                ctx->renderer.RenderRiver(ctx->lastFrame, ctx->lastConfig);
                if (ctx->bridge.Mount(ctx->exeDir, ctx->renderer.SharedSurfaceHandle(), metrics)) {
                    tintide::LogInfo("Main", "TaskbarCreated automatic re-mount SUCCEEDED.");
                } else {
                    tintide::LogError("Main", "TaskbarCreated automatic re-mount failed during TapBridge::Mount.");
                }
            }
        }
        return 0;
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
        probeOnly ? "Tintide started in --probe (Step 0A) mode." : "Tintide started in Step 1B live pigment river mode."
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

    tintide::TaskbarMetrics metrics{};
    if (!tintide::TapBridge::QueryPrimaryTaskbar(metrics)) {
        tintide::LogError("Main", "Primary taskbar (Shell_TrayWnd) not found.");
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    const std::filesystem::path shaderPath = ResolveRiverShaderPath(exeDir);
    const std::filesystem::path configPath = exeDir / L"config.json";
    tintide::LogInfo("Main", "River shader  : " + tintide::Logger::WideToUtf8(shaderPath.wstring()));
    tintide::LogInfo("Main", "Config file   : " + tintide::Logger::WideToUtf8(configPath.wstring()));

    const bool initialSystemLightTheme = QuerySystemUsesLightTheme();
    tintide::LogInfo(
        "Main",
        std::string("SystemUsesLightTheme = ") +
            (initialSystemLightTheme ? "1 (Light taskbar / dark text)" : "0 (Dark taskbar / white text)")
    );

    tintide::ConfigStore configStore;
    configStore.Initialize(configPath);
    const tintide::AppConfig initialConfig = configStore.CurrentConfig();

    HostContext ctx{};
    ctx.exeDir = exeDir;
    ctx.metrics = metrics;
    ctx.lastConfig = initialConfig;
    ctx.taskbarCreatedMsg = ::RegisterWindowMessageW(L"TaskbarCreated");

    // Register a hidden top-level window (NOT HWND_MESSAGE) so it receives TaskbarCreated broadcasts.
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

    if (!ctx.renderer.Initialize(
            metrics.widthPx,
            metrics.heightPx,
            metrics.logicalWidth,
            metrics.logicalHeight,
            shaderPath)) {
        tintide::LogError("Main", "D3DRenderer::Initialize failed; aborting mount.");
        ::DestroyWindow(hostHwnd);
        ::UnregisterClassW(kHostWindowClass, wc.hInstance);
        configStore.Stop();
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    // Seed initial simulation frame before mounting so first composed frame is clean.
    tintide::sim::TideSim tideSim;
    tintide::sim::PigmentSim pigmentSim;
    pigmentSim.Reset(initialConfig.colorPreset);

    tintide::RenderFrame initialFrame{};
    {
        const tintide::DesktopSnapshot initSnap = BuildPreviewSnapshot(initialConfig, metrics, initialSystemLightTheme);
        tideSim.Step(1.0f / 60.0f, initSnap, initialConfig, initialFrame);
        pigmentSim.Step(1.0f / 60.0f, initialConfig, initialFrame);
        ctx.lastFrame = initialFrame;
        ctx.renderer.RenderRiver(initialFrame, initialConfig);
    }

    if (!ctx.bridge.Mount(exeDir, ctx.renderer.SharedSurfaceHandle(), metrics)) {
        tintide::LogError("Main", "TapBridge::Mount failed; see logs above.");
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

    std::cout << "[Tintide Step 1B - Pigment River & 0.1s Hot-Reload Active]\n";
    std::cout << "  Taskbar  : " << metrics.widthPx << "x" << metrics.heightPx
              << " px (" << metrics.logicalWidth << "x" << metrics.logicalHeight << " logical @ "
              << (metrics.dpi * 100u / 96u) << "% DPI)\n";
    std::cout << "  Shader   : " << tintide::Logger::WideToUtf8(shaderPath.wstring()) << " (hot-reload ~0.1s)\n";
    std::cout << "  Config   : " << tintide::Logger::WideToUtf8(configPath.wstring()) << " (hot-reload ~0.1s)\n";
    std::cout << "  Host Log : " << tintide::Logger::WideToUtf8(tintide::Logger::Instance().LogFilePath().wstring()) << "\n";
    std::cout << "  TAP  Log : " << tintide::Logger::WideToUtf8(tintide::TapBridge::GetTapLogPath().wstring()) << "\n";
    std::cout << "  Preview  : Edit config.json -> preview.mode (desktop | max | dip),\n";
    std::cout << "             colorPreset (white | warm | dark | mint), preview.themeMode (auto | dark | light).\n";
    std::cout << "  Exit     : Press Ctrl+C to exit cleanly and restore the native Windows 11 taskbar.\n";

    // Dedicated render thread paced by DwmFlush() — UI message pump never blocks.
    std::jthread renderThread([&ctx, &configStore, &tideSim, &pigmentSim, initialConfig, initialSystemLightTheme](
                                  std::stop_token stopToken) {
        tintide::AppConfig activeConfig = initialConfig;
        std::uint64_t seenConfigGen = 0;
        configStore.PollLatest(seenConfigGen, activeConfig);

        bool autoLightTheme = initialSystemLightTheme;
        auto lastFrameTime = std::chrono::steady_clock::now();

        while (!stopToken.stop_requested()) {
            const auto now = std::chrono::steady_clock::now();
            const float dt = std::chrono::duration<float>(now - lastFrameTime).count();
            lastFrameTime = now;

            if (configStore.PollLatest(seenConfigGen, activeConfig)) {
                if (activeConfig.preview.themeMode == "auto") {
                    autoLightTheme = QuerySystemUsesLightTheme();
                }
                pigmentSim.SetTargetPreset(activeConfig.colorPreset);
            }

            tintide::TaskbarMetrics currentMetrics{};
            {
                std::lock_guard<std::mutex> lock(ctx.renderMutex);
                currentMetrics = ctx.metrics;
            }

            const tintide::DesktopSnapshot snap = BuildPreviewSnapshot(activeConfig, currentMetrics, autoLightTheme);
            tintide::RenderFrame frame{};
            tideSim.Step(dt, snap, activeConfig, frame);
            pigmentSim.Step(dt, activeConfig, frame);

            {
                std::lock_guard<std::mutex> lock(ctx.renderMutex);
                ctx.lastFrame = frame;
                ctx.lastConfig = activeConfig;
                if (ctx.renderer.IsReady()) {
                    ctx.renderer.RenderRiver(frame, activeConfig);
                }
            }

            const HRESULT hrFlush = ::DwmFlush();
            if (FAILED(hrFlush)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
            }
        }
    });

    // Main UI message pump
    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    tintide::LogInfo("Main", "Shutdown requested; stopping watchers, render thread, and detaching TAP.");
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

    tintide::LogInfo("Main", "Tintide Step 1B exited cleanly.");
    tintide::Logger::Instance().Shutdown();
    return 0;
}
