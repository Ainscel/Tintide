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

ProbeResult TapBridge::RunReadOnlyProbe(
    const std::filesystem::path& exeDir,
    const wchar_t* initData
) {
    const wchar_t* effectiveInitData =
        (initData != nullptr && initData[0] != L'\0') ? initData : tap::kProbeInitPrefix;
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
    result.injected = InjectTapDll(metrics.explorerPid, stagedDll, effectiveInitData, hr, endpoint);
    result.hresult = hr;
    result.endpointUsed = endpoint;
    return result;
}

bool TapBridge::MountAll(
    const std::filesystem::path& exeDir,
    const std::vector<TaskbarMountRequest>& requests,
    bool initialVisible,
    std::vector<std::uint64_t>* outNotReadyKeys
) {
    Detach();
    lastMountHResult_ = S_OK;
    lastAclFixFailed_ = false;
    if (outNotReadyKeys != nullptr) {
        outNotReadyKeys->clear();
    }

    if (requests.empty()) {
        LogError("TapBridge", "MountAll called with empty taskbar request list.");
        return false;
    }

    const TaskbarMetrics& primaryMetrics = requests.front().metrics;
    if (primaryMetrics.explorerPid == 0 || requests.front().sharedSurfaceHandle == nullptr) {
        LogError("TapBridge", "MountAll called with invalid primary taskbar metrics or null surface.");
        return false;
    }

    const std::filesystem::path tapDllPath = exeDir / tap::kTapDllFileName;
    if (!std::filesystem::exists(tapDllPath)) {
        LogError("TapBridge", "TAP DLL missing at " + Logger::WideToUtf8(tapDllPath.wstring()));
        return false;
    }

    LogOsAndTaskbarEnvironment(primaryMetrics);

    const unsigned long explorerPid = primaryMetrics.explorerPid;
    const std::uint64_t hostDllHash = ComputeFileFnv1a64(tapDllPath);
    const std::wstring v2PipeName = std::wstring(tap::kTapServerPipePrefix) + std::to_wstring(explorerPid);
    const std::wstring legacyPipeName = std::wstring(tap::kLegacyTapServerPipePrefix) + std::to_wstring(explorerPid);

    // Gracefully retire any pre-V2 48-byte dormant TAP server before using V2 56-byte protocol.
    if (UniqueHandle legacyPipe = TryOpenTapPipe(legacyPipeName, 1, 10)) {
        LogInfo("TapBridge", "Detected legacy v1 dormant TAP server; sending 48-byte ShutdownTap for seamless upgrade.");
        tap::LegacyTapMessageV1 legacyShutdown{};
        legacyShutdown.magic = tap::kTapMessageMagic;
        legacyShutdown.command = tap::TapCommand::ShutdownTap;
        tap::TapReply legacyReply{};
        WriteExact(legacyPipe.Get(), &legacyShutdown, static_cast<DWORD>(sizeof(legacyShutdown)));
        ReadExact(legacyPipe.Get(), &legacyReply, static_cast<DWORD>(sizeof(legacyReply)));
        legacyPipe.Reset();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    auto connectOrInjectV2 = [&](UniqueHandle& outPipe, bool& outWasReused) -> bool {
        outPipe.Reset();
        outWasReused = false;
        bool needsInject = true;

        UniqueHandle pipe = TryOpenTapPipe(v2PipeName, 2, 40);
        if (pipe) {
            tap::TapMessage hello{};
            hello.magic = tap::kTapMessageMagic;
            hello.command = tap::TapCommand::Hello;
            hello.dllHash = hostDllHash;

            tap::TapReply reply{};
            if (TransactTap(pipe.Get(), hello, reply)) {
                if (reply.status == tap::TapStatus::Ok) {
                    LogInfo("TapBridge", "Reconnected to existing dormant TAP V2 server in explorer.exe (0 re-injection!).");
                    needsInject = false;
                    outWasReused = true;
                } else {
                    LogInfo(
                        "TapBridge",
                        "Dormant TAP V2 DLL hash differs (newer build detected); requesting graceful TAP upgrade."
                    );
                    tap::TapMessage shutdownMsg{};
                    shutdownMsg.magic = tap::kTapMessageMagic;
                    shutdownMsg.command = tap::TapCommand::ShutdownTap;
                    tap::TapReply shutdownReply{};
                    TransactTap(pipe.Get(), shutdownMsg, shutdownReply);
                    pipe.Reset();
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
            } else {
                LogWarn("TapBridge", "Hello handshake on existing V2 pipe failed; will re-inject.");
                pipe.Reset();
            }
        }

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
            if (!InjectTapDll(explorerPid, stagedDll, initData, hrInject, endpointUsed)) {
                lastMountHResult_ = hrInject;
                return false;
            }

            LogInfo("TapBridge", "Waiting for newly injected persistent TAP V2 pipe server " + Logger::WideToUtf8(v2PipeName) + "...");
            pipe = TryOpenTapPipe(v2PipeName, 80, 50);
            if (!pipe) {
                LogError("TapBridge", "Timed out waiting for TAP V2 pipe server to start.");
                return false;
            }

            tap::TapMessage hello{};
            hello.magic = tap::kTapMessageMagic;
            hello.command = tap::TapCommand::Hello;
            hello.dllHash = hostDllHash;
            tap::TapReply reply{};
            if (!TransactTap(pipe.Get(), hello, reply) || reply.status != tap::TapStatus::Ok) {
                LogError("TapBridge", "Hello handshake failed after fresh TAP V2 injection.");
                return false;
            }
            LogInfo("TapBridge", "Connected & verified newly injected persistent TAP V2 server.");
        }

        outPipe = std::move(pipe);
        return true;
    };

    UniqueHandle explorerProc(::OpenProcess(PROCESS_DUP_HANDLE, FALSE, explorerPid));
    if (!explorerProc) {
        LogError(
            "TapBridge",
            "OpenProcess(explorer.exe, PROCESS_DUP_HANDLE) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }

    UniqueHandle pipe;
    bool wasReused = false;
    if (!connectOrInjectV2(pipe, wasReused)) {
        return false;
    }

    bool primaryMounted = false;
    bool watchdogAttached = false;
    std::size_t mountedCount = 0;
    std::vector<const TaskbarMountRequest*> notReadyRequests;

    auto sendMountRequest = [&](
        const TaskbarMountRequest& req,
        std::vector<const TaskbarMountRequest*>* notReadySink
    ) -> bool {
        if (req.sharedSurfaceHandle == nullptr || req.metrics.hwnd == nullptr) {
            return true;
        }

        HANDLE dupSurface = nullptr;
        if (!::DuplicateHandle(
                ::GetCurrentProcess(),
                req.sharedSurfaceHandle,
                explorerProc.Get(),
                &dupSurface,
                0,
                FALSE,
                DUPLICATE_SAME_ACCESS)) {
            LogError("TapBridge", "DuplicateHandle(surfaceHandle) failed: " + Logger::FormatWin32Error(::GetLastError()));
            return true;
        }

        HANDLE dupHostProc = nullptr;
        if (!watchdogAttached) {
            if (!::DuplicateHandle(
                    ::GetCurrentProcess(),
                    ::GetCurrentProcess(),
                    explorerProc.Get(),
                    &dupHostProc,
                    SYNCHRONIZE,
                    FALSE,
                    0)) {
                LogError("TapBridge", "DuplicateHandle(hostProcess) failed: " + Logger::FormatWin32Error(::GetLastError()));
            }
        }

        tap::TapMessage mountMsg{};
        mountMsg.magic = tap::kTapMessageMagic;
        mountMsg.command = tap::TapCommand::MountSurface;
        mountMsg.targetTaskbarHwnd = req.metrics.TaskbarKey();
        mountMsg.surfaceHandleValue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dupSurface));
        mountMsg.hostProcessHandleValue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dupHostProc));
        mountMsg.dllHash = hostDllHash;
        mountMsg.logicalWidth = req.metrics.logicalWidth;
        mountMsg.logicalHeight = req.metrics.logicalHeight;
        mountMsg.visible = initialVisible ? 1u : 0u;

        tap::TapReply mountReply{};
        if (!TransactTap(pipe.Get(), mountMsg, mountReply)) {
            LogError("TapBridge", "MountSurface pipe transaction failed.");
            return false;
        }
        if (mountReply.status == tap::TapStatus::Ok) {
            ++mountedCount;
            if (dupHostProc != nullptr) {
                watchdogAttached = true;
            }
            if (req.metrics.isPrimary) {
                primaryMounted = true;
            }
            std::ostringstream oss;
            oss << "Mounted taskbar=0x" << std::hex << req.metrics.TaskbarKey()
                << std::dec << (req.metrics.isPrimary ? " [Primary]" : " [Secondary]")
                << " logical=" << req.metrics.logicalWidth << "x" << req.metrics.logicalHeight;
            LogInfo("TapBridge", oss.str());
        } else if (mountReply.status == tap::TapStatus::NotReady) {
            if (notReadySink != nullptr) {
                notReadySink->push_back(&req);
            }
            std::ostringstream oss;
            oss << "TAP reported NotReady for taskbar=0x" << std::hex << req.metrics.TaskbarKey()
                << (req.metrics.isPrimary ? " [Primary]" : " [Secondary]");
            LogWarn("TapBridge", oss.str());
        } else {
            LogWarn(
                "TapBridge",
                "MountSurface failed for taskbar with status=" +
                    std::to_string(static_cast<std::uint32_t>(mountReply.status))
            );
        }
        return true;
    };

    for (const auto& req : requests) {
        if (!sendMountRequest(req, &notReadyRequests)) {
            return false;
        }
    }

    // If we reused an existing dormant TAP V2 server that missed newly attached monitor(s),
    // trigger an in-place same-UI-thread RescanSlots without shutting down or re-injecting explorer.exe.
    std::vector<const TaskbarMountRequest*> remainingNotReady;
    if (wasReused && !notReadyRequests.empty()) {
        LogInfo(
            "TapBridge",
            "Reused dormant TAP missed " + std::to_string(notReadyRequests.size()) +
                " taskbar slot(s); requesting in-place RescanSlots (0 re-injection)."
        );
        tap::TapMessage rescanMsg{};
        rescanMsg.magic = tap::kTapMessageMagic;
        rescanMsg.command = tap::TapCommand::RescanSlots;
        tap::TapReply rescanReply{};
        if (!TransactTap(pipe.Get(), rescanMsg, rescanReply)) {
            LogError("TapBridge", "RescanSlots pipe transaction failed during MountAll.");
            return false;
        }
        if (rescanReply.status == tap::TapStatus::Ok) {
            for (const TaskbarMountRequest* req : notReadyRequests) {
                if (!sendMountRequest(*req, &remainingNotReady)) {
                    return false;
                }
            }
        } else {
            remainingNotReady = notReadyRequests;
            LogWarn(
                "TapBridge",
                "RescanSlots during MountAll returned status=" +
                    std::to_string(static_cast<std::uint32_t>(rescanReply.status))
            );
        }
    } else {
        remainingNotReady = notReadyRequests;
    }

    if (!primaryMounted && mountedCount == 0) {
        LogError("TapBridge", "MountAll failed: zero taskbar surfaces mounted.");
        return false;
    }

    if (outNotReadyKeys != nullptr) {
        outNotReadyKeys->reserve(remainingNotReady.size());
        for (const TaskbarMountRequest* req : remainingNotReady) {
            outNotReadyKeys->push_back(req->metrics.TaskbarKey());
        }
    }

    pipeHandle_ = std::move(pipe);
    connectedExplorerPid_ = explorerPid;
    connectedDllHash_ = hostDllHash;
    LogInfo(
        "TapBridge",
        "MountAll acknowledged by persistent TAP V2 server (" + std::to_string(mountedCount) +
            "/" + std::to_string(requests.size()) + " taskbar(s) mounted)."
    );
    return true;
}

TapOpStatus TapBridge::RescanSlots() {
    if (!pipeHandle_) {
        LogWarn("TapBridge", "RescanSlots called while pipe is disconnected.");
        return TapOpStatus::PipeDisconnected;
    }

    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::RescanSlots;

    tap::TapReply reply{};
    if (!TransactTap(pipeHandle_.Get(), msg, reply)) {
        LogWarn("TapBridge", "RescanSlots pipe transaction failed; closing stale pipe handle.");
        pipeHandle_.Reset();
        connectedExplorerPid_ = 0;
        connectedDllHash_ = 0;
        return TapOpStatus::PipeDisconnected;
    }

    if (reply.status == tap::TapStatus::Ok) {
        LogInfo("TapBridge", "In-place TAP RescanSlots SUCCEEDED (0 re-injection).");
        return TapOpStatus::Ok;
    }
    if (reply.status == tap::TapStatus::NotReady) {
        LogWarn("TapBridge", "In-place TAP RescanSlots returned NotReady.");
        return TapOpStatus::NotReady;
    }
    LogWarn(
        "TapBridge",
        "In-place TAP RescanSlots failed (status=" +
            std::to_string(static_cast<std::uint32_t>(reply.status)) + ")."
    );
    return TapOpStatus::Failed;
}

TapOpStatus TapBridge::MountSingleSurface(
    const TaskbarMetrics& metrics,
    HANDLE sharedSurfaceHandle,
    bool initialVisible
) {
    if (!pipeHandle_ || connectedExplorerPid_ == 0) {
        return TapOpStatus::PipeDisconnected;
    }
    if (metrics.hwnd == nullptr || sharedSurfaceHandle == nullptr || metrics.explorerPid != connectedExplorerPid_) {
        LogWarn("TapBridge", "MountSingleSurface rejected: invalid metrics/surface or mismatched explorerPid.");
        return TapOpStatus::Failed;
    }

    UniqueHandle explorerProc(::OpenProcess(PROCESS_DUP_HANDLE, FALSE, connectedExplorerPid_));
    if (!explorerProc) {
        LogError(
            "TapBridge",
            "MountSingleSurface OpenProcess(explorer.exe, PROCESS_DUP_HANDLE) failed: " +
                Logger::FormatWin32Error(::GetLastError())
        );
        return TapOpStatus::Failed;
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
        LogError(
            "TapBridge",
            "MountSingleSurface DuplicateHandle(surfaceHandle) failed: " +
                Logger::FormatWin32Error(::GetLastError())
        );
        return TapOpStatus::Failed;
    }

    tap::TapMessage mountMsg{};
    mountMsg.magic = tap::kTapMessageMagic;
    mountMsg.command = tap::TapCommand::MountSurface;
    mountMsg.targetTaskbarHwnd = metrics.TaskbarKey();
    mountMsg.surfaceHandleValue = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dupSurface));
    mountMsg.hostProcessHandleValue = 0; // Keep existing session Watchdog intact
    mountMsg.dllHash = connectedDllHash_;
    mountMsg.logicalWidth = metrics.logicalWidth;
    mountMsg.logicalHeight = metrics.logicalHeight;
    mountMsg.visible = initialVisible ? 1u : 0u;

    tap::TapReply reply{};
    if (!TransactTap(pipeHandle_.Get(), mountMsg, reply)) {
        LogWarn("TapBridge", "MountSingleSurface pipe transaction failed; closing stale pipe handle.");
        pipeHandle_.Reset();
        connectedExplorerPid_ = 0;
        connectedDllHash_ = 0;
        return TapOpStatus::PipeDisconnected;
    }

    if (reply.status == tap::TapStatus::Ok) {
        std::ostringstream oss;
        oss << "Incrementally mounted taskbar=0x" << std::hex << metrics.TaskbarKey()
            << std::dec << (metrics.isPrimary ? " [Primary]" : " [Secondary]")
            << " logical=" << metrics.logicalWidth << "x" << metrics.logicalHeight;
        LogInfo("TapBridge", oss.str());
        return TapOpStatus::Ok;
    }
    if (reply.status == tap::TapStatus::NotReady) {
        std::ostringstream oss;
        oss << "MountSingleSurface reported NotReady for taskbar=0x" << std::hex << metrics.TaskbarKey()
            << (metrics.isPrimary ? " [Primary]" : " [Secondary]");
        LogWarn("TapBridge", oss.str());
        return TapOpStatus::NotReady;
    }

    LogWarn(
        "TapBridge",
        "MountSingleSurface failed with status=" +
            std::to_string(static_cast<std::uint32_t>(reply.status))
    );
    return TapOpStatus::Failed;
}

bool TapBridge::WritePipeMessage(const void* data, std::uint32_t size) {
    if (!pipeHandle_) {
        return false;
    }
    return WriteExact(pipeHandle_.Get(), data, static_cast<DWORD>(size));
}

TapOpStatus TapBridge::SyncSizeAndHealthStatus(
    std::uint64_t taskbarHwnd,
    float logicalWidth,
    float logicalHeight
) {
    if (!pipeHandle_) {
        LogWarn("TapBridge", "SyncSizeAndHealth called while pipe is disconnected.");
        return TapOpStatus::PipeDisconnected;
    }

    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::SyncSize;
    msg.targetTaskbarHwnd = taskbarHwnd;
    msg.logicalWidth = logicalWidth;
    msg.logicalHeight = logicalHeight;

    tap::TapReply reply{};
    if (!TransactTap(pipeHandle_.Get(), msg, reply)) {
        LogWarn("TapBridge", "SyncSizeAndHealth pipe transaction failed; closing stale pipe handle.");
        pipeHandle_.Reset();
        connectedExplorerPid_ = 0;
        connectedDllHash_ = 0;
        return TapOpStatus::PipeDisconnected;
    }

    if (reply.status == tap::TapStatus::Ok) {
        return TapOpStatus::Ok;
    }
    std::ostringstream oss;
    oss << "SyncSizeAndHealth rejected by TAP for taskbar=0x" << std::hex << taskbarHwnd
        << std::dec << " (status=" << static_cast<std::uint32_t>(reply.status) << ").";
    LogWarn("TapBridge", oss.str());
    return (reply.status == tap::TapStatus::NotReady) ? TapOpStatus::NotReady : TapOpStatus::Failed;
}

bool TapBridge::SyncSizeAndHealth(std::uint64_t taskbarHwnd, float logicalWidth, float logicalHeight) {
    return SyncSizeAndHealthStatus(taskbarHwnd, logicalWidth, logicalHeight) == TapOpStatus::Ok;
}

bool TapBridge::UnmountSurface(std::uint64_t taskbarHwnd) {
    if (!pipeHandle_ || taskbarHwnd == 0) {
        return false;
    }
    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::UnmountSurface;
    msg.targetTaskbarHwnd = taskbarHwnd;
    tap::TapReply reply{};
    if (!TransactTap(pipeHandle_.Get(), msg, reply)) {
        LogWarn("TapBridge", "UnmountSurface pipe transaction failed; closing stale pipe handle.");
        pipeHandle_.Reset();
        connectedExplorerPid_ = 0;
        connectedDllHash_ = 0;
        return false;
    }
    return reply.status == tap::TapStatus::Ok;
}

bool TapBridge::SetVisible(bool visible, std::uint64_t taskbarHwnd) {
    if (!pipeHandle_) {
        return false;
    }
    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::SetVisible;
    msg.targetTaskbarHwnd = taskbarHwnd;
    msg.visible = visible ? 1u : 0u;
    tap::TapReply reply{};
    return TransactTap(pipeHandle_.Get(), msg, reply) && reply.status == tap::TapStatus::Ok;
}

bool TapBridge::SetTrayShadow(bool enabled, bool lightTheme, std::uint64_t taskbarHwnd) {
    if (!pipeHandle_) {
        return false;
    }
    tap::TapMessage msg{};
    msg.magic = tap::kTapMessageMagic;
    msg.command = tap::TapCommand::SetTrayShadow;
    msg.targetTaskbarHwnd = taskbarHwnd;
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
    connectedDllHash_ = 0;
    if (shutdownTapServer) {
        LogInfo("TapBridge", "Sent ShutdownTap command (TAP restored all taskbars and stopped pipe server).");
    } else {
        LogInfo("TapBridge", "Sent Detach command (TAP returned to dormant sleep) and closed host pipe handle.");
    }
}

void TapBridge::ShutdownDormantTapIfRunning() {
    TaskbarMetrics metrics{};
    if (!QueryPrimaryTaskbar(metrics) || metrics.explorerPid == 0) {
        return;
    }

    const std::wstring v2PipeName = std::wstring(tap::kTapServerPipePrefix) + std::to_wstring(metrics.explorerPid);
    if (UniqueHandle pipe = TryOpenTapPipe(v2PipeName, 2, 40)) {
        tap::TapMessage msg{};
        msg.magic = tap::kTapMessageMagic;
        msg.command = tap::TapCommand::ShutdownTap;
        tap::TapReply reply{};
        if (TransactTap(pipe.Get(), msg, reply)) {
            LogInfo("TapBridge", "Sent ShutdownTap to dormant TAP V2 server in explorer.exe.");
        } else {
            LogWarn("TapBridge", "Failed to transact ShutdownTap with dormant TAP V2 server.");
        }
    }

    const std::wstring legacyPipeName = std::wstring(tap::kLegacyTapServerPipePrefix) + std::to_wstring(metrics.explorerPid);
    if (UniqueHandle legacyPipe = TryOpenTapPipe(legacyPipeName, 1, 20)) {
        tap::LegacyTapMessageV1 legacyMsg{};
        legacyMsg.magic = tap::kTapMessageMagic;
        legacyMsg.command = tap::TapCommand::ShutdownTap;
        tap::TapReply reply{};
        WriteExact(legacyPipe.Get(), &legacyMsg, static_cast<DWORD>(sizeof(legacyMsg)));
        ReadExact(legacyPipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
        LogInfo("TapBridge", "Sent legacy ShutdownTap to pre-V2 dormant TAP server in explorer.exe.");
    }
}

} // namespace tintide
