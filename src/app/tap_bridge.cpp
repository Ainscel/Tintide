#include "app/tap_bridge.hpp"

#include "core/logger.hpp"
#include "core/tap_contract.hpp"

#include <Windows.h>
#include <AclAPI.h>
#include <sddl.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace tintide {

namespace {

using InitializeXamlDiagnosticsExFn = HRESULT(WINAPI*)(
    LPCWSTR endPointName,
    DWORD pid,
    LPCWSTR wszDllXamlDiagnostics,
    LPCWSTR wszTAPDllName,
    CLSID tapClsid,
    LPCWSTR wszInitializationData
);

using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);

std::uint64_t ComputeFileFnv1a64(const std::filesystem::path& filePath) {
    std::ifstream in(filePath, std::ios::binary);
    if (!in.is_open()) {
        return 0;
    }
    std::uint64_t hash = 14695981039346656037ull;
    std::vector<char> buf(65536);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize count = in.gcount();
        for (std::streamsize i = 0; i < count; ++i) {
            hash ^= static_cast<std::uint8_t>(buf[static_cast<std::size_t>(i)]);
            hash *= 1099511628211ull;
        }
    }
    return hash;
}

std::wstring FormatHex64(std::uint64_t value) {
    std::wostringstream oss;
    oss << std::hex << std::setw(16) << std::setfill(L'0') << value;
    return oss.str();
}

bool WriteExact(HANDLE pipe, const void* data, DWORD totalBytes) {
    const auto* src = static_cast<const std::uint8_t*>(data);
    DWORD offset = 0;
    while (offset < totalBytes) {
        DWORD written = 0;
        if (!::WriteFile(pipe, src + offset, totalBytes - offset, &written, nullptr) || written == 0) {
            return false;
        }
        offset += written;
    }
    return true;
}

bool ReadExact(HANDLE pipe, void* data, DWORD totalBytes) {
    auto* dst = static_cast<std::uint8_t*>(data);
    DWORD offset = 0;
    while (offset < totalBytes) {
        DWORD readNow = 0;
        if (!::ReadFile(pipe, dst + offset, totalBytes - offset, &readNow, nullptr) || readNow == 0) {
            return false;
        }
        offset += readNow;
    }
    return true;
}

bool TransactTap(HANDLE pipe, const tap::TapMessage& msg, tap::TapReply& outReply) {
    if (!WriteExact(pipe, &msg, static_cast<DWORD>(sizeof(msg)))) {
        return false;
    }
    if (!ReadExact(pipe, &outReply, static_cast<DWORD>(sizeof(outReply)))) {
        return false;
    }
    return outReply.magic == tap::kTapMessageMagic;
}

UniqueHandle TryOpenTapPipe(const std::wstring& pipeName, int maxAttempts, int sleepMs) {
    for (int attempt = 0; attempt < maxAttempts; ++attempt) {
        HANDLE raw = ::CreateFileW(
            pipeName.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );
        if (raw != INVALID_HANDLE_VALUE) {
            return UniqueHandle(raw);
        }
        const DWORD err = ::GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            ::WaitNamedPipeW(pipeName.c_str(), static_cast<DWORD>(std::max(50, sleepMs)));
        } else if (attempt + 1 < maxAttempts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        }
    }
    return {};
}

void LogOsAndTaskbarEnvironment(const TaskbarMetrics& metrics) {
    HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    if (ntdll != nullptr) {
        auto rtlGetVersion = reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"));
        if (rtlGetVersion != nullptr) {
            RTL_OSVERSIONINFOW ver{};
            ver.dwOSVersionInfoSize = sizeof(ver);
            if (rtlGetVersion(&ver) == 0) {
                std::ostringstream oss;
                oss << "OS Version: Windows " << ver.dwMajorVersion << "." << ver.dwMinorVersion
                    << " Build " << ver.dwBuildNumber;
                LogInfo("TapBridge", oss.str());
            }
        }
    }

    std::ostringstream oss;
    oss << "Shell_TrayWnd HWND=0x" << std::hex << reinterpret_cast<std::uintptr_t>(metrics.hwnd)
        << std::dec << " explorerPid=" << metrics.explorerPid
        << " physical=" << metrics.widthPx << "x" << metrics.heightPx
        << " logical=" << metrics.logicalWidth << "x" << metrics.logicalHeight
        << " dpi=" << metrics.dpi << " (" << (metrics.dpi * 100u / 96u) << "%)";
    LogInfo("TapBridge", oss.str());
}

void LogExplorerXamlModules(DWORD explorerPid) {
    UniqueHandle snap(::CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, explorerPid));
    if (!snap) {
        LogWarn(
            "TapBridge",
            "CreateToolhelp32Snapshot(explorer.exe modules) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return;
    }

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (!::Module32FirstW(snap.Get(), &me)) {
        return;
    }

    std::ostringstream oss;
    oss << "Loaded XAML/Taskbar modules in explorer.exe:";
    int matched = 0;
    do {
        std::string modName = Logger::WideToUtf8(me.szModule);
        std::string lower = modName;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (lower.find("xaml") != std::string::npos ||
            lower.find("taskbar") != std::string::npos ||
            lower.find("composition") != std::string::npos ||
            lower.find("dcomp") != std::string::npos) {
            oss << "\n    - " << modName << " (" << Logger::WideToUtf8(me.szExePath) << ")";
            ++matched;
        }
    } while (::Module32NextW(snap.Get(), &me));

    if (matched == 0) {
        oss << " (none matched)";
    }
    LogInfo("TapBridge", oss.str());
}

std::filesystem::path StageTapDllForSession(const std::filesystem::path& exeDir, const std::filesystem::path& sourceDll) {
    const std::filesystem::path runtimeDir = exeDir / L"tap_runtime";
    std::error_code ec;
    std::filesystem::create_directories(runtimeDir, ec);
    if (ec) {
        LogWarn("TapBridge", "Could not create tap_runtime dir; falling back to direct TAP DLL path.");
        return sourceDll;
    }

    for (const auto& entry : std::filesystem::directory_iterator(runtimeDir, ec)) {
        if (entry.is_regular_file()) {
            std::error_code rmEc;
            std::filesystem::remove(entry.path(), rmEc);
        }
    }

    const DWORD pid = ::GetCurrentProcessId();
    const ULONGLONG tick = ::GetTickCount64();
    const std::wstring stagedName =
        L"Tintide.TaskbarTap_" + std::to_wstring(pid) + L"_" + std::to_wstring(tick) + L".dll";
    const std::filesystem::path stagedPath = runtimeDir / stagedName;

    if (!::CopyFileW(sourceDll.c_str(), stagedPath.c_str(), FALSE)) {
        LogWarn(
            "TapBridge",
            "CopyFileW to staged TAP DLL failed (" + Logger::FormatWin32Error(::GetLastError()) +
            "); falling back to direct TAP DLL path."
        );
        return sourceDll;
    }

    LogInfo("TapBridge", "Staged fresh TAP DLL for injection: " + Logger::WideToUtf8(stagedPath.wstring()));
    return stagedPath;
}

bool InjectTapDll(
    DWORD explorerPid,
    const std::filesystem::path& tapDllPath,
    const std::wstring& initData,
    HRESULT& outHr,
    std::string& outEndpoint
) {
    UniqueModule xamlDll(::LoadLibraryW(L"Windows.UI.Xaml.dll"));
    if (!xamlDll) {
        const DWORD err = ::GetLastError();
        LogError("TapBridge", "LoadLibraryW(Windows.UI.Xaml.dll) failed: " + Logger::FormatWin32Error(err));
        outHr = HRESULT_FROM_WIN32(err);
        return false;
    }

    auto initDiagEx = reinterpret_cast<InitializeXamlDiagnosticsExFn>(
        ::GetProcAddress(xamlDll.Get(), "InitializeXamlDiagnosticsEx")
    );
    if (initDiagEx == nullptr) {
        const DWORD err = ::GetLastError();
        LogError(
            "TapBridge",
            "GetProcAddress(Windows.UI.Xaml.dll, InitializeXamlDiagnosticsEx) failed: " +
            Logger::FormatWin32Error(err)
        );
        outHr = HRESULT_FROM_WIN32(err);
        return false;
    }

    const std::array<const wchar_t*, 4> endpoints = {
        L"VisualDiagConnection1",
        L"VisualDiagConnection2",
        L"VisualDiagConnection3",
        L"VisualDiagConnection4"
    };

    HRESULT lastHr = E_FAIL;
    for (const wchar_t* endpoint : endpoints) {
        const std::string epUtf8 = Logger::WideToUtf8(endpoint);
        LogInfo(
            "TapBridge",
            "Calling InitializeXamlDiagnosticsEx(endpoint=" + epUtf8 +
            ", pid=" + std::to_string(explorerPid) +
            ", initData=\"" + Logger::WideToUtf8(initData) + "\")..."
        );
        const HRESULT hr = initDiagEx(
            endpoint,
            explorerPid,
            nullptr,
            tapDllPath.c_str(),
            tap::kTintideTapClsid,
            initData.c_str()
        );
        LogInfo("TapBridge", "InitializeXamlDiagnosticsEx(" + epUtf8 + ") -> " + Logger::FormatHResult(hr));
        lastHr = hr;
        if (SUCCEEDED(hr)) {
            outHr = hr;
            outEndpoint = epUtf8;
            return true;
        }
    }

    outHr = lastHr;
    LogError("TapBridge", "All VisualDiagConnection endpoints failed; last HRESULT=" + Logger::FormatHResult(lastHr));
    return false;
}

} // namespace

TapBridge::~TapBridge() {
    Detach();
}

std::filesystem::path TapBridge::GetTapLogPath() {
    wchar_t tempDir[MAX_PATH]{};
    const DWORD len = ::GetTempPathW(MAX_PATH, tempDir);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(tempDir) / tap::kTapLogFileName;
    }
    return std::filesystem::path(L"C:\\Windows\\Temp") / tap::kTapLogFileName;
}

bool TapBridge::QueryPrimaryTaskbar(TaskbarMetrics& outMetrics) {
    HWND shellTrayWnd = ::FindWindowW(L"Shell_TrayWnd", nullptr);
    if (shellTrayWnd == nullptr) {
        return false;
    }

    DWORD explorerPid = 0;
    ::GetWindowThreadProcessId(shellTrayWnd, &explorerPid);
    if (explorerPid == 0) {
        return false;
    }

    RECT rect{};
    if (!::GetWindowRect(shellTrayWnd, &rect)) {
        return false;
    }

    const UINT dpi = ::GetDpiForWindow(shellTrayWnd);
    const std::uint32_t safeDpi = (dpi > 0) ? dpi : 96u;
    const std::uint32_t widthPx = static_cast<std::uint32_t>(std::max<LONG>(1, rect.right - rect.left));
    const std::uint32_t heightPx = static_cast<std::uint32_t>(std::max<LONG>(1, rect.bottom - rect.top));
    const float scale = static_cast<float>(safeDpi) / 96.0f;

    outMetrics.hwnd = shellTrayWnd;
    outMetrics.explorerPid = explorerPid;
    outMetrics.widthPx = widthPx;
    outMetrics.heightPx = heightPx;
    outMetrics.dpi = safeDpi;
    outMetrics.logicalWidth = static_cast<float>(widthPx) / scale;
    outMetrics.logicalHeight = static_cast<float>(heightPx) / scale;
    return true;
}

bool TapBridge::CheckAllApplicationPackagesRxAcl(const std::filesystem::path& path) {
    UniqueSid appPackagesSid;
    if (!::ConvertStringSidToSidW(L"S-1-15-2-1", appPackagesSid.Put())) {
        return false;
    }

    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR rawSd = nullptr;
    const DWORD secErr = ::GetNamedSecurityInfoW(
        path.c_str(),
        SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        &dacl,
        nullptr,
        &rawSd
    );
    UniqueLocalMem sdGuard(rawSd);
    if (secErr != ERROR_SUCCESS || dacl == nullptr) {
        return false;
    }

    ACL_SIZE_INFORMATION aclInfo{};
    if (!::GetAclInformation(dacl, &aclInfo, sizeof(aclInfo), AclSizeInformation)) {
        return false;
    }

    constexpr ACCESS_MASK kRequiredRx = FILE_READ_DATA | FILE_EXECUTE;
    for (DWORD i = 0; i < aclInfo.AceCount; ++i) {
        LPVOID acePtr = nullptr;
        if (!::GetAce(dacl, i, &acePtr) || acePtr == nullptr) {
            continue;
        }
        const auto* header = static_cast<const ACE_HEADER*>(acePtr);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
            continue;
        }
        const auto* allowAce = static_cast<const ACCESS_ALLOWED_ACE*>(acePtr);
        PSID aceSid = reinterpret_cast<PSID>(const_cast<DWORD*>(&allowAce->SidStart));
        if (::EqualSid(aceSid, appPackagesSid.Get())) {
            const ACCESS_MASK mask = allowAce->Mask;
            const bool hasGenericRx = ((mask & GENERIC_READ) != 0 && (mask & GENERIC_EXECUTE) != 0) ||
                                      ((mask & GENERIC_ALL) != 0);
            const bool hasFileRx = ((mask & kRequiredRx) == kRequiredRx);
            if (hasGenericRx || hasFileRx) {
                return true;
            }
        }
    }

    return false;
}

ProbeResult TapBridge::RunReadOnlyProbe(const std::filesystem::path& exeDir) {
    ProbeResult result{};
    result.tapDllPath = exeDir / tap::kTapDllFileName;
    result.tapLogPath = GetTapLogPath();

    LogInfo("TapBridge", "Starting Step 0A read-only XAML visual tree probe.");
    if (!std::filesystem::exists(result.tapDllPath)) {
        LogError("TapBridge", "TAP DLL not found at expected path.");
        result.hresult = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        return result;
    }

    result.aclVerified = CheckAllApplicationPackagesRxAcl(exeDir) && CheckAllApplicationPackagesRxAcl(result.tapDllPath);

    TaskbarMetrics metrics{};
    if (!QueryPrimaryTaskbar(metrics)) {
        LogError("TapBridge", "QueryPrimaryTaskbar failed.");
        result.hresult = E_FAIL;
        return result;
    }
    result.explorerPid = metrics.explorerPid;

    LogOsAndTaskbarEnvironment(metrics);
    LogExplorerXamlModules(metrics.explorerPid);

    const std::filesystem::path stagedDll = StageTapDllForSession(exeDir, result.tapDllPath);
    HRESULT hr = E_FAIL;
    std::string endpoint;
    result.injected = InjectTapDll(metrics.explorerPid, stagedDll, tap::kProbeInitPrefix, hr, endpoint);
    result.hresult = hr;
    result.endpointUsed = endpoint;
    return result;
}

bool TapBridge::Mount(
    const std::filesystem::path& exeDir,
    HANDLE sharedSurfaceHandle,
    const TaskbarMetrics& metrics
) {
    Detach();

    if (sharedSurfaceHandle == nullptr) {
        LogError("TapBridge", "Mount called with null sharedSurfaceHandle.");
        return false;
    }

    const std::filesystem::path tapDllPath = exeDir / tap::kTapDllFileName;
    if (!std::filesystem::exists(tapDllPath)) {
        LogError("TapBridge", "TAP DLL missing at " + Logger::WideToUtf8(tapDllPath.wstring()));
        return false;
    }

    LogOsAndTaskbarEnvironment(metrics);

    const std::uint64_t hostDllHash = ComputeFileFnv1a64(tapDllPath);
    const std::wstring pipeName = std::wstring(tap::kTapServerPipePrefix) + std::to_wstring(metrics.explorerPid);

    // 1. Reconnect-first: check if our persistent dormant TAP server is already running inside this explorer.exe.
    UniqueHandle pipe = TryOpenTapPipe(pipeName, 2, 40);
    bool needsInject = true;

    if (pipe) {
        tap::TapMessage hello{};
        hello.magic = tap::kTapMessageMagic;
        hello.command = tap::TapCommand::Hello;
        hello.dllHash = hostDllHash;

        tap::TapReply reply{};
        if (TransactTap(pipe.Get(), hello, reply)) {
            if (reply.status == tap::TapStatus::Ok) {
                LogInfo("TapBridge", "Reconnected to existing dormant TAP server in explorer.exe (0 re-injection!).");
                needsInject = false;
            } else if (reply.status == tap::TapStatus::HashMismatch) {
                LogInfo("TapBridge", "Dormant TAP DLL hash differs (newer build detected); requesting graceful TAP upgrade.");
                tap::TapMessage shutdownMsg{};
                shutdownMsg.magic = tap::kTapMessageMagic;
                shutdownMsg.command = tap::TapCommand::ShutdownTap;
                tap::TapReply shutdownReply{};
                TransactTap(pipe.Get(), shutdownMsg, shutdownReply);
                pipe.Reset();
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            } else {
                LogWarn("TapBridge", "Existing TAP replied with unexpected status; will re-inject.");
                pipe.Reset();
            }
        } else {
            LogWarn("TapBridge", "Hello handshake on existing pipe failed; will re-inject.");
            pipe.Reset();
        }
    }

    // 2. First-time injection on a fresh explorer.exe (or after a dev TAP DLL upgrade).
    if (needsInject) {
        const bool dirAclOk = CheckAllApplicationPackagesRxAcl(exeDir);
        const bool dllAclOk = CheckAllApplicationPackagesRxAcl(tapDllPath);
        if (!dirAclOk || !dllAclOk) {
            LogInfo(
                "TapBridge",
                "ACL notice: explicit S-1-15-2-1 ACE not detected (dir=" + std::string(dirAclOk ? "OK" : "ABSENT") +
                ", dll=" + std::string(dllAclOk ? "OK" : "ABSENT") + "); proceeding with standard user ACL."
            );
        }

        const std::filesystem::path stagedDll = StageTapDllForSession(exeDir, tapDllPath);
        const std::wstring initData = std::wstring(tap::kServeInitPrefix) + FormatHex64(hostDllHash);

        HRESULT hrInject = E_FAIL;
        std::string endpointUsed;
        if (!InjectTapDll(metrics.explorerPid, stagedDll, initData, hrInject, endpointUsed)) {
            return false;
        }

        LogInfo("TapBridge", "Waiting for newly injected persistent TAP pipe server " + Logger::WideToUtf8(pipeName) + "...");
        pipe = TryOpenTapPipe(pipeName, 80, 50);
        if (!pipe) {
            LogError("TapBridge", "Timed out waiting for TAP pipe server to start.");
            return false;
        }

        tap::TapMessage hello{};
        hello.magic = tap::kTapMessageMagic;
        hello.command = tap::TapCommand::Hello;
        hello.dllHash = hostDllHash;
        tap::TapReply reply{};
        if (!TransactTap(pipe.Get(), hello, reply) || reply.status != tap::TapStatus::Ok) {
            LogError("TapBridge", "Hello handshake failed after fresh TAP injection.");
            return false;
        }
        LogInfo("TapBridge", "Connected & verified newly injected persistent TAP server.");
    }

    // 3. Duplicate DComp shared surface handle & host process handle (for 10ms Watchdog) into explorer.exe.
    UniqueHandle explorerProc(::OpenProcess(PROCESS_DUP_HANDLE, FALSE, metrics.explorerPid));
    if (!explorerProc) {
        LogError(
            "TapBridge",
            "OpenProcess(explorer.exe, PROCESS_DUP_HANDLE) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }

    HANDLE dupSurface = nullptr;
    if (!::DuplicateHandle(
            ::GetCurrentProcess(),
            sharedSurfaceHandle,
            explorerProc.Get(),
            &dupSurface,
            0,
            FALSE,
            DUPLICATE_SAME_ACCESS)) {
        LogError("TapBridge", "DuplicateHandle(surfaceHandle) failed: " + Logger::FormatWin32Error(::GetLastError()));
        return false;
    }

    HANDLE dupHostProc = nullptr;
    if (!::DuplicateHandle(
            ::GetCurrentProcess(),
            ::GetCurrentProcess(),
            explorerProc.Get(),
            &dupHostProc,
            SYNCHRONIZE,
            FALSE,
            0)) {
        LogError("TapBridge", "DuplicateHandle(hostProcess) failed: " + Logger::FormatWin32Error(::GetLastError()));
        return false;
    }

    tap::TapMessage mountMsg{};
    mountMsg.magic = tap::kTapMessageMagic;
    mountMsg.command = tap::TapCommand::MountSurface;
    mountMsg.surfaceHandleValue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dupSurface));
    mountMsg.hostProcessHandleValue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dupHostProc));
    mountMsg.dllHash = hostDllHash;
    mountMsg.logicalWidth = metrics.logicalWidth;
    mountMsg.logicalHeight = metrics.logicalHeight;
    mountMsg.visible = 1;

    tap::TapReply mountReply{};
    if (!TransactTap(pipe.Get(), mountMsg, mountReply) || mountReply.status != tap::TapStatus::Ok) {
        LogError("TapBridge", "MountSurface transaction failed.");
        return false;
    }

    pipeHandle_ = std::move(pipe);
    connectedExplorerPid_ = metrics.explorerPid;
    LogInfo("TapBridge", "MountSurface acknowledged by persistent TAP server.");
    return true;
}

bool TapBridge::WritePipeMessage(const void* data, std::uint32_t size) {
    if (!pipeHandle_) {
        return false;
    }
    return WriteExact(pipeHandle_.Get(), data, static_cast<DWORD>(size));
}

bool TapBridge::SetVisible(bool visible) {
    if (!pipeHandle_) {
        return false;
    }
    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::SetVisible;
    msg.visible = visible ? 1u : 0u;
    tap::TapReply reply{};
    return TransactTap(pipeHandle_.Get(), msg, reply) && reply.status == tap::TapStatus::Ok;
}

void TapBridge::Detach() {
    if (!pipeHandle_) {
        return;
    }
    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::Detach;
    tap::TapReply reply{};
    TransactTap(pipeHandle_.Get(), msg, reply);
    pipeHandle_.Reset();
    connectedExplorerPid_ = 0;
    LogInfo("TapBridge", "Sent Detach command (TAP returned to dormant sleep) and closed host pipe handle.");
}

} // namespace tintide
