#include "app/startup_manager.hpp"

#include "core/logger.hpp"
#include "core/raii.hpp"

#include <Windows.h>
#include <sddl.h>
#include <taskschd.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace tintide {

namespace {

using Microsoft::WRL::ComPtr;

constexpr wchar_t kTaskNamePrefix[] = L"TintideAutoStart_";
constexpr wchar_t kLegacyRunSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kLegacyRunValueName[] = L"Tintide";

std::wstring UnquotePath(const std::wstring& value) {
    std::wstring trimmed = value;
    while (!trimmed.empty() && std::iswspace(trimmed.front()) != 0) {
        trimmed.erase(trimmed.begin());
    }
    while (!trimmed.empty() && std::iswspace(trimmed.back()) != 0) {
        trimmed.pop_back();
    }
    if (trimmed.size() >= 2 && trimmed.front() == L'"' && trimmed.back() == L'"') {
        return trimmed.substr(1, trimmed.size() - 2);
    }
    return trimmed;
}

std::wstring QuoteIfNeeded(const std::filesystem::path& exePath) {
    const std::wstring raw = exePath.wstring();
    if (raw.find(L' ') != std::wstring::npos &&
        !(raw.size() >= 2 && raw.front() == L'"' && raw.back() == L'"')) {
        return L"\"" + raw + L"\"";
    }
    return raw;
}

bool StartsWithCaseInsensitive(std::wstring_view text, std::wstring_view prefix) {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(text[i]) != std::towlower(prefix[i])) {
            return false;
        }
    }
    return true;
}

bool PathsEqualCaseInsensitive(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ecA;
    std::error_code ecB;
    const std::filesystem::path normA = std::filesystem::weakly_canonical(a, ecA);
    const std::filesystem::path normB = std::filesystem::weakly_canonical(b, ecB);
    std::wstring sA = (ecA ? a : normA).wstring();
    std::wstring sB = (ecB ? b : normB).wstring();
    std::transform(sA.begin(), sA.end(), sA.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    std::transform(sB.begin(), sB.end(), sB.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return sA == sB;
}

UniqueBstr AllocBstr(std::wstring_view text) {
    return UniqueBstr(::SysAllocStringLen(text.data(), static_cast<UINT>(text.size())));
}

bool QueryCurrentUserSid(std::wstring& outSid) {
    outSid.clear();

    UniqueHandle token;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, token.Put())) {
        LogError(
            "StartupManager",
            "OpenProcessToken(TOKEN_QUERY) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }

    DWORD needed = 0;
    ::GetTokenInformation(token.Get(), TokenUser, nullptr, 0, &needed);
    const DWORD sizeErr = ::GetLastError();
    if (sizeErr != ERROR_INSUFFICIENT_BUFFER || needed == 0) {
        LogError(
            "StartupManager",
            "GetTokenInformation(TokenUser size) failed: " + Logger::FormatWin32Error(sizeErr)
        );
        return false;
    }

    std::vector<BYTE> buffer(needed);
    if (!::GetTokenInformation(token.Get(), TokenUser, buffer.data(), needed, &needed)) {
        LogError(
            "StartupManager",
            "GetTokenInformation(TokenUser data) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }

    const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(buffer.data());
    LPWSTR rawSid = nullptr;
    if (!::ConvertSidToStringSidW(tokenUser->User.Sid, &rawSid) || rawSid == nullptr) {
        LogError(
            "StartupManager",
            "ConvertSidToStringSidW failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }
    UniqueLocalMem sidGuard(rawSid);
    outSid.assign(rawSid);
    return !outSid.empty();
}

void RemoveLegacyRunEntry() {
    UniqueRegKey key;
    const LONG openRc = ::RegOpenKeyExW(
        HKEY_CURRENT_USER,
        kLegacyRunSubKey,
        0,
        KEY_SET_VALUE,
        key.Put()
    );
    if (openRc == ERROR_FILE_NOT_FOUND) {
        return;
    }
    if (openRc != ERROR_SUCCESS) {
        LogWarn(
            "StartupManager",
            "RegOpenKeyExW(legacy Run) failed: " + Logger::FormatWin32Error(static_cast<DWORD>(openRc))
        );
        return;
    }

    const LONG delRc = ::RegDeleteValueW(key.Get(), kLegacyRunValueName);
    if (delRc == ERROR_SUCCESS) {
        LogInfo("StartupManager", "Removed legacy HKCU\\...\\Run\\Tintide entry.");
    } else if (delRc != ERROR_FILE_NOT_FOUND) {
        LogWarn(
            "StartupManager",
            "RegDeleteValueW(legacy Run\\Tintide) failed: " + Logger::FormatWin32Error(static_cast<DWORD>(delRc))
        );
    }
}

bool ConnectTaskScheduler(ComPtr<ITaskService>& outService, ComPtr<ITaskFolder>& outRootFolder) {
    outService.Reset();
    outRootFolder.Reset();

    HRESULT hr = ::CoCreateInstance(
        CLSID_TaskScheduler,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(outService.GetAddressOf())
    );
    if (FAILED(hr) || !outService) {
        LogError("StartupManager", "CoCreateInstance(CLSID_TaskScheduler) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    UniqueVariant empty;
    hr = outService->Connect(empty.Get(), empty.Get(), empty.Get(), empty.Get());
    if (FAILED(hr)) {
        LogError("StartupManager", "ITaskService::Connect failed: " + Logger::FormatHResult(hr));
        return false;
    }

    UniqueBstr rootPath = AllocBstr(L"\\");
    if (!rootPath) {
        LogError("StartupManager", "SysAllocString(\"\\\\\") failed.");
        return false;
    }

    hr = outService->GetFolder(rootPath.Get(), outRootFolder.GetAddressOf());
    if (FAILED(hr) || !outRootFolder) {
        LogError("StartupManager", "ITaskService::GetFolder(\\) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    return true;
}

bool IsTaskNotFoundHr(HRESULT hr) noexcept {
    return hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
           hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
}

} // namespace

bool StartupManager::QueryEnabled(const std::filesystem::path& exePath) {
    std::wstring userSid;
    if (!QueryCurrentUserSid(userSid)) {
        return false;
    }

    ComPtr<ITaskService> service;
    ComPtr<ITaskFolder> rootFolder;
    if (!ConnectTaskScheduler(service, rootFolder)) {
        return false;
    }

    const std::wstring taskName = std::wstring(kTaskNamePrefix) + userSid;
    UniqueBstr taskNameBstr = AllocBstr(taskName);
    if (!taskNameBstr) {
        return false;
    }

    ComPtr<IRegisteredTask> task;
    HRESULT hr = rootFolder->GetTask(taskNameBstr.Get(), task.GetAddressOf());
    if (IsTaskNotFoundHr(hr)) {
        return false;
    }
    if (FAILED(hr) || !task) {
        LogWarn(
            "StartupManager",
            "ITaskFolder::GetTask(" + Logger::WideToUtf8(taskName) + ") failed: " + Logger::FormatHResult(hr)
        );
        return false;
    }

    VARIANT_BOOL enabled = VARIANT_FALSE;
    hr = task->get_Enabled(&enabled);
    if (FAILED(hr) || enabled != VARIANT_TRUE) {
        return false;
    }

    ComPtr<ITaskDefinition> taskDef;
    if (FAILED(task->get_Definition(taskDef.GetAddressOf())) || !taskDef) {
        return true;
    }
    ComPtr<IActionCollection> actions;
    if (FAILED(taskDef->get_Actions(actions.GetAddressOf())) || !actions) {
        return true;
    }

    long count = 0;
    if (FAILED(actions->get_Count(&count)) || count <= 0) {
        return false;
    }

    for (long i = 1; i <= count; ++i) {
        ComPtr<IAction> action;
        if (FAILED(actions->get_Item(i, action.GetAddressOf())) || !action) {
            continue;
        }
        ComPtr<IExecAction> execAction;
        if (FAILED(action.As(&execAction)) || !execAction) {
            continue;
        }
        UniqueBstr rawPath;
        if (SUCCEEDED(execAction->get_Path(rawPath.Put())) && rawPath) {
            const std::filesystem::path storedPath(UnquotePath(rawPath.Get()));
            if (PathsEqualCaseInsensitive(storedPath, exePath)) {
                return true;
            }
            std::error_code ec;
            if (std::filesystem::exists(storedPath, ec)) {
                return true;
            }
        }
    }

    return false;
}

bool StartupManager::SetEnabled(bool enabled, const std::filesystem::path& exePath) {
    RemoveLegacyRunEntry();

    std::wstring userSid;
    if (!QueryCurrentUserSid(userSid)) {
        return false;
    }

    ComPtr<ITaskService> service;
    ComPtr<ITaskFolder> rootFolder;
    if (!ConnectTaskScheduler(service, rootFolder)) {
        return false;
    }

    const std::wstring taskName = std::wstring(kTaskNamePrefix) + userSid;
    UniqueBstr taskNameBstr = AllocBstr(taskName);
    if (!taskNameBstr) {
        LogError("StartupManager", "SysAllocString(taskName) failed.");
        return false;
    }

    if (!enabled) {
        const HRESULT hr = rootFolder->DeleteTask(taskNameBstr.Get(), 0);
        if (IsTaskNotFoundHr(hr)) {
            LogInfo(
                "StartupManager",
                "Windows auto-start already disabled (task '" + Logger::WideToUtf8(taskName) + "' not present)."
            );
            return true;
        }
        if (FAILED(hr)) {
            LogError(
                "StartupManager",
                "ITaskFolder::DeleteTask(" + Logger::WideToUtf8(taskName) + ") failed: " + Logger::FormatHResult(hr)
            );
            return false;
        }
        LogInfo(
            "StartupManager",
            "Disabled Windows auto-start (deleted scheduled task '\\" + Logger::WideToUtf8(taskName) + "')."
        );
        return true;
    }

    ComPtr<ITaskDefinition> taskDef;
    HRESULT hr = service->NewTask(0, taskDef.GetAddressOf());
    if (FAILED(hr) || !taskDef) {
        LogError("StartupManager", "ITaskService::NewTask failed: " + Logger::FormatHResult(hr));
        return false;
    }

    // Registration metadata
    {
        ComPtr<IRegistrationInfo> regInfo;
        hr = taskDef->get_RegistrationInfo(regInfo.GetAddressOf());
        if (SUCCEEDED(hr) && regInfo) {
            UniqueBstr author = AllocBstr(L"Tintide");
            UniqueBstr desc = AllocBstr(L"Launch Tintide seamlessly with zero delay on Windows logon.");
            if (author) {
                regInfo->put_Author(author.Get());
            }
            if (desc) {
                regInfo->put_Description(desc.Get());
            }
        }
    }

    // Principal: standard non-elevated interactive token (zero UAC)
    {
        ComPtr<IPrincipal> principal;
        hr = taskDef->get_Principal(principal.GetAddressOf());
        if (FAILED(hr) || !principal) {
            LogError("StartupManager", "ITaskDefinition::get_Principal failed: " + Logger::FormatHResult(hr));
            return false;
        }
        hr = principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
        if (FAILED(hr)) {
            LogError("StartupManager", "IPrincipal::put_LogonType failed: " + Logger::FormatHResult(hr));
            return false;
        }
        hr = principal->put_RunLevel(TASK_RUNLEVEL_LUA);
        if (FAILED(hr)) {
            LogError("StartupManager", "IPrincipal::put_RunLevel failed: " + Logger::FormatHResult(hr));
            return false;
        }
    }

    // Settings: battery-friendly, never kill after 72h, ignore duplicate triggers
    {
        ComPtr<ITaskSettings> settings;
        hr = taskDef->get_Settings(settings.GetAddressOf());
        if (FAILED(hr) || !settings) {
            LogError("StartupManager", "ITaskDefinition::get_Settings failed: " + Logger::FormatHResult(hr));
            return false;
        }
        settings->put_Enabled(VARIANT_TRUE);
        settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
        settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
        settings->put_Priority(5);
        settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
        UniqueBstr noTimeLimit = AllocBstr(L"PT0S");
        if (noTimeLimit) {
            settings->put_ExecutionTimeLimit(noTimeLimit.Get());
        }
    }

    // Trigger: TASK_TRIGGER_LOGON bound to current user SID with zero delay (PT0S)
    {
        ComPtr<ITriggerCollection> triggers;
        hr = taskDef->get_Triggers(triggers.GetAddressOf());
        if (FAILED(hr) || !triggers) {
            LogError("StartupManager", "ITaskDefinition::get_Triggers failed: " + Logger::FormatHResult(hr));
            return false;
        }

        ComPtr<ITrigger> trigger;
        hr = triggers->Create(TASK_TRIGGER_LOGON, trigger.GetAddressOf());
        if (FAILED(hr) || !trigger) {
            LogError("StartupManager", "ITriggerCollection::Create(LOGON) failed: " + Logger::FormatHResult(hr));
            return false;
        }

        ComPtr<ILogonTrigger> logonTrigger;
        hr = trigger.As(&logonTrigger);
        if (FAILED(hr) || !logonTrigger) {
            LogError("StartupManager", "QueryInterface(ILogonTrigger) failed: " + Logger::FormatHResult(hr));
            return false;
        }

        logonTrigger->put_Enabled(VARIANT_TRUE);
        UniqueBstr delayZero = AllocBstr(L"PT0S");
        if (delayZero) {
            logonTrigger->put_Delay(delayZero.Get());
        }
        UniqueBstr sidBstr = AllocBstr(userSid);
        if (!sidBstr) {
            LogError("StartupManager", "SysAllocString(userSid) failed.");
            return false;
        }
        hr = logonTrigger->put_UserId(sidBstr.Get());
        if (FAILED(hr)) {
            LogError("StartupManager", "ILogonTrigger::put_UserId failed: " + Logger::FormatHResult(hr));
            return false;
        }
    }

    // Action: launch Tintide.exe --autostart
    const std::wstring actionPathStr = QuoteIfNeeded(exePath);
    {
        ComPtr<IActionCollection> actions;
        hr = taskDef->get_Actions(actions.GetAddressOf());
        if (FAILED(hr) || !actions) {
            LogError("StartupManager", "ITaskDefinition::get_Actions failed: " + Logger::FormatHResult(hr));
            return false;
        }

        ComPtr<IAction> action;
        hr = actions->Create(TASK_ACTION_EXEC, action.GetAddressOf());
        if (FAILED(hr) || !action) {
            LogError("StartupManager", "IActionCollection::Create(EXEC) failed: " + Logger::FormatHResult(hr));
            return false;
        }

        ComPtr<IExecAction> execAction;
        hr = action.As(&execAction);
        if (FAILED(hr) || !execAction) {
            LogError("StartupManager", "QueryInterface(IExecAction) failed: " + Logger::FormatHResult(hr));
            return false;
        }

        UniqueBstr pathBstr = AllocBstr(actionPathStr);
        UniqueBstr argsBstr = AllocBstr(L"--autostart");
        UniqueBstr workDirBstr = AllocBstr(exePath.parent_path().wstring());
        if (!pathBstr || !argsBstr || !workDirBstr) {
            LogError("StartupManager", "SysAllocString for exec action failed.");
            return false;
        }

        hr = execAction->put_Path(pathBstr.Get());
        if (FAILED(hr)) {
            LogError("StartupManager", "IExecAction::put_Path failed: " + Logger::FormatHResult(hr));
            return false;
        }
        hr = execAction->put_Arguments(argsBstr.Get());
        if (FAILED(hr)) {
            LogError("StartupManager", "IExecAction::put_Arguments failed: " + Logger::FormatHResult(hr));
            return false;
        }
        execAction->put_WorkingDirectory(workDirBstr.Get());
    }

    UniqueVariant empty;
    ComPtr<IRegisteredTask> registeredTask;
    hr = rootFolder->RegisterTaskDefinition(
        taskNameBstr.Get(),
        taskDef.Get(),
        TASK_CREATE_OR_UPDATE,
        empty.Get(),
        empty.Get(),
        TASK_LOGON_INTERACTIVE_TOKEN,
        empty.Get(),
        registeredTask.GetAddressOf()
    );
    if (FAILED(hr)) {
        LogError(
            "StartupManager",
            "ITaskFolder::RegisterTaskDefinition(" + Logger::WideToUtf8(taskName) + ") failed: " +
                Logger::FormatHResult(hr)
        );
        return false;
    }

    LogInfo(
        "StartupManager",
        "Enabled zero-delay logon scheduled task '\\" + Logger::WideToUtf8(taskName) +
            "' -> " + Logger::WideToUtf8(actionPathStr) + " --autostart"
    );
    return true;
}

bool StartupManager::CleanupAllStartups() {
    RemoveLegacyRunEntry();

    ComPtr<ITaskService> service;
    ComPtr<ITaskFolder> rootFolder;
    if (!ConnectTaskScheduler(service, rootFolder)) {
        return false;
    }

    ComPtr<IRegisteredTaskCollection> tasks;
    HRESULT hr = rootFolder->GetTasks(TASK_ENUM_HIDDEN, tasks.GetAddressOf());
    if (FAILED(hr) || !tasks) {
        LogError("StartupManager", "ITaskFolder::GetTasks failed: " + Logger::FormatHResult(hr));
        return false;
    }

    long count = 0;
    hr = tasks->get_Count(&count);
    if (FAILED(hr)) {
        LogError("StartupManager", "IRegisteredTaskCollection::get_Count failed: " + Logger::FormatHResult(hr));
        return false;
    }

    std::vector<std::wstring> matchingNames;
    for (long i = 1; i <= count; ++i) {
        VARIANT idx{};
        ::VariantInit(&idx);
        idx.vt = VT_I4;
        idx.lVal = i;

        ComPtr<IRegisteredTask> task;
        if (FAILED(tasks->get_Item(idx, task.GetAddressOf())) || !task) {
            continue;
        }
        UniqueBstr nameBstr;
        if (SUCCEEDED(task->get_Name(nameBstr.Put())) && nameBstr) {
            const std::wstring_view nameView(nameBstr.Get());
            if (StartsWithCaseInsensitive(nameView, kTaskNamePrefix)) {
                matchingNames.emplace_back(nameView);
            }
        }
    }

    bool allOk = true;
    for (const std::wstring& taskName : matchingNames) {
        UniqueBstr nameBstr = AllocBstr(taskName);
        if (!nameBstr) {
            allOk = false;
            continue;
        }
        hr = rootFolder->DeleteTask(nameBstr.Get(), 0);
        if (SUCCEEDED(hr) || IsTaskNotFoundHr(hr)) {
            LogInfo(
                "StartupManager",
                "Removed scheduled task '\\" + Logger::WideToUtf8(taskName) + "' during cleanup."
            );
        } else {
            LogWarn(
                "StartupManager",
                "Failed to remove scheduled task '\\" + Logger::WideToUtf8(taskName) +
                    "' during cleanup: " + Logger::FormatHResult(hr)
            );
            allOk = false;
        }
    }

    LogInfo(
        "StartupManager",
        "Startup cleanup complete (matched " + std::to_string(matchingNames.size()) + " scheduled task(s))."
    );
    return allOk;
}

} // namespace tintide
