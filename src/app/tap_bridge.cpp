#include "app/tap_bridge.hpp"

#include "core/app_paths.hpp"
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

std::filesystem::path StageTapDllForSession(
    const std::filesystem::path& exeDir,
    const std::filesystem::path& sourceDll,
    bool& outAclOk
) {
    outAclOk = false;
    const std::filesystem::path runtimeDir = GetTapRuntimeDirectory();
    std::error_code ec;
    std::filesystem::create_directories(runtimeDir, ec);
    if (ec) {
        LogWarn(
            "TapBridge",
            "Could not create tap_runtime dir '" + Logger::WideToUtf8(runtimeDir.wstring()) +
                "'; falling back to direct TAP DLL path."
        );
        const bool dirOk = TapBridge::EnsureAllApplicationPackagesRxAcl(exeDir, true);
        const bool dllOk = TapBridge::EnsureAllApplicationPackagesRxAcl(sourceDll, false);
        outAclOk = dirOk && dllOk;
        return sourceDll;
    }

    const bool dirAclOk = TapBridge::EnsureAllApplicationPackagesRxAcl(runtimeDir, true);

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
        const bool fallbackDirOk = TapBridge::EnsureAllApplicationPackagesRxAcl(exeDir, true);
        const bool fallbackDllOk = TapBridge::EnsureAllApplicationPackagesRxAcl(sourceDll, false);
        outAclOk = fallbackDirOk && fallbackDllOk;
        return sourceDll;
    }

    const bool stagedDllAclOk = TapBridge::EnsureAllApplicationPackagesRxAcl(stagedPath, false);
    outAclOk = dirAclOk && stagedDllAclOk;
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
    return TaskbarTracker::QueryPrimaryTaskbar(outMetrics);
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

bool TapBridge::EnsureAllApplicationPackagesRxAcl(
    const std::filesystem::path& path,
    bool isDirectory,
    unsigned long* outWin32Error
) {
    if (outWin32Error != nullptr) {
        *outWin32Error = ERROR_SUCCESS;
    }
    if (CheckAllApplicationPackagesRxAcl(path)) {
        return true;
    }

    UniqueSid appPackagesSid;
    if (!::ConvertStringSidToSidW(L"S-1-15-2-1", appPackagesSid.Put())) {
        const DWORD err = ::GetLastError();
        if (outWin32Error != nullptr) {
            *outWin32Error = err;
        }
        LogWarn("TapBridge", "ConvertStringSidToSidW(S-1-15-2-1) failed: " + Logger::FormatWin32Error(err));
        return false;
    }

    PACL oldDacl = nullptr;
    PSECURITY_DESCRIPTOR rawSd = nullptr;
    const DWORD getErr = ::GetNamedSecurityInfoW(
        path.c_str(),
        SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        &oldDacl,
        nullptr,
        &rawSd
    );
    UniqueLocalMem sdGuard(rawSd);
    if (getErr != ERROR_SUCCESS) {
        if (outWin32Error != nullptr) {
            *outWin32Error = getErr;
        }
        LogWarn(
            "TapBridge",
            "GetNamedSecurityInfoW failed for '" + Logger::WideToUtf8(path.wstring()) +
                "': " + Logger::FormatWin32Error(getErr)
        );
        return false;
    }

    EXPLICIT_ACCESS_W ea{};
    ea.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    ea.grfAccessMode = GRANT_ACCESS;
    ea.grfInheritance = isDirectory ? (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) : NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(appPackagesSid.Get());

    PACL rawNewDacl = nullptr;
    const DWORD aclErr = ::SetEntriesInAclW(1, &ea, oldDacl, &rawNewDacl);
    UniqueLocalMem newDaclGuard(rawNewDacl);
    if (aclErr != ERROR_SUCCESS || rawNewDacl == nullptr) {
        if (outWin32Error != nullptr) {
            *outWin32Error = aclErr;
        }
        LogWarn(
            "TapBridge",
            "SetEntriesInAclW(S-1-15-2-1 RX) failed for '" + Logger::WideToUtf8(path.wstring()) +
                "': " + Logger::FormatWin32Error(aclErr)
        );
        return false;
    }

    std::wstring mutablePath = path.wstring();
    const DWORD setErr = ::SetNamedSecurityInfoW(
        mutablePath.data(),
        SE_FILE_OBJECT,
        DACL_SECURITY_INFORMATION,
        nullptr,
        nullptr,
        rawNewDacl,
        nullptr
    );
    if (setErr != ERROR_SUCCESS) {
        if (outWin32Error != nullptr) {
            *outWin32Error = setErr;
        }
        LogWarn(
            "TapBridge",
            "SetNamedSecurityInfoW(S-1-15-2-1 RX) failed for '" + Logger::WideToUtf8(path.wstring()) +
                "': " + Logger::FormatWin32Error(setErr)
        );
        return false;
    }

    LogInfo(
        "TapBridge",
        "Granted ALL APPLICATION PACKAGES (S-1-15-2-1) RX ACL on '" + Logger::WideToUtf8(path.wstring()) + "'."
    );
    return true;
}

ProbeResult TapBridge::RunReadOnlyProbe(const std::filesystem::path& exeDir) {
    ProbeResult result{};
    result.tapDllPath = exeDir / tap::kTapDllFileName;
    result.tapLogPath = GetTapLogPath();

    LogInfo("TapBridge", "Starting read-only XAML visual tree probe.");
    if (!std::filesystem::exists(result.tapDllPath)) {
        LogError("TapBridge", "TAP DLL not found at expected path.");
        result.hresult = HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        return result;
    }

    TaskbarMetrics metrics{};
    if (!QueryPrimaryTaskbar(metrics)) {
        LogError("TapBridge", "QueryPrimaryTaskbar failed.");
        result.hresult = E_FAIL;
        return result;
    }
    result.explorerPid = metrics.explorerPid;

    LogOsAndTaskbarEnvironment(metrics);
    LogExplorerXamlModules(metrics.explorerPid);

    bool stagedAclOk = false;
    const std::filesystem::path stagedDll = StageTapDllForSession(exeDir, result.tapDllPath, stagedAclOk);
    result.aclVerified = stagedAclOk;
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
    lastMountHResult_ = S_OK;
    lastAclFixFailed_ = false;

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
        bool stagedAclOk = false;
        const std::filesystem::path stagedDll = StageTapDllForSession(exeDir, tapDllPath, stagedAclOk);
        if (!stagedAclOk) {
            lastAclFixFailed_ = true;
            LogWarn(
                "TapBridge",
                "Could not guarantee ALL APPLICATION PACKAGES (S-1-15-2-1) RX ACL on staged TAP DLL; attempting injection anyway."
            );
        }

        const std::wstring initData = std::wstring(tap::kServeInitPrefix) + FormatHex64(hostDllHash);

        HRESULT hrInject = E_FAIL;
        std::string endpointUsed;
        if (!InjectTapDll(metrics.explorerPid, stagedDll, initData, hrInject, endpointUsed)) {
            lastMountHResult_ = hrInject;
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

bool TapBridge::SyncSizeAndHealth(float logicalWidth, float logicalHeight) {
    if (!pipeHandle_) {
        LogWarn("TapBridge", "SyncSizeAndHealth called while pipe is disconnected.");
        return false;
    }

    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::SyncSize;
    msg.logicalWidth = logicalWidth;
    msg.logicalHeight = logicalHeight;

    tap::TapReply reply{};
    if (!TransactTap(pipeHandle_.Get(), msg, reply)) {
        LogWarn("TapBridge", "SyncSizeAndHealth pipe transaction failed; closing stale pipe handle.");
        pipeHandle_.Reset();
        connectedExplorerPid_ = 0;
        return false;
    }

    if (reply.status != tap::TapStatus::Ok) {
        LogWarn(
            "TapBridge",
            "SyncSizeAndHealth rejected by TAP (status=" +
                std::to_string(static_cast<std::uint32_t>(reply.status)) + "); remount required."
        );
        return false;
    }
    return true;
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

bool TapBridge::SetTrayShadow(bool enabled, bool lightTheme) {
    if (!pipeHandle_) {
        return false;
    }
    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::SetTrayShadow;
    msg.visible = enabled ? 1u : 0u;
    msg.reserved = lightTheme ? 1u : 0u;
    tap::TapReply reply{};
    return TransactTap(pipeHandle_.Get(), msg, reply) && reply.status == tap::TapStatus::Ok;
}

void TapBridge::Detach(bool shutdownTapServer) {
    if (!pipeHandle_) {
        return;
    }
    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = shutdownTapServer ? tap::TapCommand::ShutdownTap : tap::TapCommand::Detach;
    tap::TapReply reply{};
    TransactTap(pipeHandle_.Get(), msg, reply);
    pipeHandle_.Reset();
    connectedExplorerPid_ = 0;
    if (shutdownTapServer) {
        LogInfo("TapBridge", "Sent ShutdownTap command (TAP restored taskbar and stopped pipe server).");
    } else {
        LogInfo("TapBridge", "Sent Detach command (TAP returned to dormant sleep) and closed host pipe handle.");
    }
}

void TapBridge::ShutdownDormantTapIfRunning() {
    TaskbarMetrics metrics{};
    if (!QueryPrimaryTaskbar(metrics) || metrics.explorerPid == 0) {
        return;
    }
    const std::wstring pipeName = std::wstring(tap::kTapServerPipePrefix) + std::to_wstring(metrics.explorerPid);
    UniqueHandle pipe = TryOpenTapPipe(pipeName, 2, 40);
    if (!pipe) {
        return;
    }
    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::ShutdownTap;
    tap::TapReply reply{};
    if (TransactTap(pipe.Get(), msg, reply)) {
        LogInfo("TapBridge", "Sent ShutdownTap to dormant TAP server in explorer.exe.");
    } else {
        LogWarn("TapBridge", "Failed to transact ShutdownTap with dormant TAP server.");
    }
}

} // namespace tintide
