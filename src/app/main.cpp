#include "app/tap_bridge.hpp"
#include "core/logger.hpp"
#include "core/raii.hpp"
#include "render/d3d_renderer.hpp"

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

struct Step0BHostContext {
    std::filesystem::path exeDir;
    UINT taskbarCreatedMsg = 0;
    std::mutex renderMutex;
    tintide::render::D3DRenderer renderer;
    tintide::TapBridge bridge;
    std::atomic<bool> remountRequested{false};
};

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* ctx = reinterpret_cast<Step0BHostContext*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
            ctx->bridge.Detach();
            if (ctx->renderer.RecreateSurface(metrics.widthPx, metrics.heightPx)) {
                ctx->renderer.RenderTestGradient(0.0f);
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
    tintide::LogInfo("Main", probeOnly ? "Tintide started in --probe (Step 0A) mode." : "Tintide started in Step 0B live mount mode.");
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

    // Single-instance guard for live mount mode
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

    Step0BHostContext ctx{};
    ctx.exeDir = exeDir;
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
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    if (!ctx.renderer.Initialize(metrics.widthPx, metrics.heightPx)) {
        tintide::LogError("Main", "D3DRenderer::Initialize failed; aborting mount.");
        ::DestroyWindow(hostHwnd);
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    // Render initial frame before mounting so first composition frame is never blank/uninitialized.
    ctx.renderer.RenderTestGradient(0.0f);

    if (!ctx.bridge.Mount(exeDir, ctx.renderer.SharedSurfaceHandle(), metrics)) {
        tintide::LogError("Main", "TapBridge::Mount failed; see logs above.");
        ::DestroyWindow(hostHwnd);
        tintide::Logger::Instance().Shutdown();
        return 1;
    }

    std::cout << "[Tintide Step 0B - Cross-Process Surface Mount Active]\n";
    std::cout << "  Taskbar  : " << metrics.widthPx << "x" << metrics.heightPx
              << " px (" << metrics.logicalWidth << "x" << metrics.logicalHeight << " logical @ "
              << (metrics.dpi * 100u / 96u) << "% DPI)\n";
    std::cout << "  Host Log : " << tintide::Logger::WideToUtf8(tintide::Logger::Instance().LogFilePath().wstring()) << "\n";
    std::cout << "  TAP  Log : " << tintide::Logger::WideToUtf8(tintide::TapBridge::GetTapLogPath().wstring()) << "\n";
    std::cout << "  Controls : Press Ctrl+C to exit gracefully (restores native taskbar),\n";
    std::cout << "             or kill Tintide.exe in Task Manager to verify 10ms Watchdog recovery,\n";
    std::cout << "             or restart explorer.exe to verify TaskbarCreated auto re-mount.\n";

    // Dedicated render thread paced by DwmFlush() — UI message pump never blocks.
    std::jthread renderThread([&ctx](std::stop_token stopToken) {
        const auto startTime = std::chrono::steady_clock::now();
        while (!stopToken.stop_requested()) {
            const float elapsed = std::chrono::duration<float>(
                std::chrono::steady_clock::now() - startTime
            ).count();
            {
                std::lock_guard<std::mutex> lock(ctx.renderMutex);
                if (ctx.renderer.IsReady()) {
                    ctx.renderer.RenderTestGradient(elapsed);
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

    tintide::LogInfo("Main", "Shutdown requested; stopping render thread and detaching TAP.");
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

    tintide::LogInfo("Main", "Tintide Step 0B exited cleanly.");
    tintide::Logger::Instance().Shutdown();
    return 0;
}
