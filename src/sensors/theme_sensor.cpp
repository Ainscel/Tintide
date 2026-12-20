#include "sensors/theme_sensor.hpp"

#include "core/logger.hpp"

#include <string>

namespace tintide::sensors {

namespace {

constexpr wchar_t kPersonalizeRegSubKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

std::string DescribeTheme(bool isLight) {
    return isLight ? "1 (Light taskbar / dark text)" : "0 (Dark taskbar / white text)";
}

} // namespace

bool ThemeSensor::QuerySystemUsesLightTheme() {
    UniqueRegKey key;
    const LONG openRes = ::RegOpenKeyExW(
        HKEY_CURRENT_USER,
        kPersonalizeRegSubKey,
        0,
        KEY_READ,
        key.Put()
    );
    if (openRes != ERROR_SUCCESS || !key) {
        LogWarn(
            "ThemeSensor",
            "RegOpenKeyExW(Personalize) failed: " +
                Logger::FormatWin32Error(static_cast<unsigned long>(openRes)) +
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
        LogWarn(
            "ThemeSensor",
            "RegQueryValueExW(SystemUsesLightTheme) failed: " +
                Logger::FormatWin32Error(static_cast<unsigned long>(queryRes)) +
                "; defaulting to dark taskbar (white text)."
        );
        return false;
    }
    return value != 0;
}

bool ThemeSensor::Start(HWND notifyHwnd, UINT notifyMsg) {
    Stop();

    notifyHwnd_ = notifyHwnd;
    notifyMsg_ = notifyMsg;

    const bool initial = QuerySystemUsesLightTheme();
    isLightTheme_.store(initial, std::memory_order_release);
    LogInfo("ThemeSensor", "Initial SystemUsesLightTheme = " + DescribeTheme(initial));

    stopEvent_.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stopEvent_) {
        LogError(
            "ThemeSensor",
            "CreateEventW(stopEvent) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }

    watchThread_ = std::jthread([this]() { WatchThreadLoop(); });
    return true;
}

void ThemeSensor::Stop() {
    if (stopEvent_) {
        ::SetEvent(stopEvent_.Get());
    }
    if (watchThread_.joinable()) {
        watchThread_.join();
    }
    stopEvent_.Reset();
    notifyHwnd_ = nullptr;
    notifyMsg_ = 0;
}

bool ThemeSensor::RefreshNow() {
    const bool queried = QuerySystemUsesLightTheme();
    const bool prev = isLightTheme_.exchange(queried, std::memory_order_acq_rel);
    if (queried != prev) {
        LogInfo(
            "ThemeSensor",
            "SystemUsesLightTheme changed: " + DescribeTheme(prev) + " -> " + DescribeTheme(queried)
        );
        return true;
    }
    return false;
}

void ThemeSensor::WatchThreadLoop() {
    UniqueRegKey key;
    const LONG openRes = ::RegOpenKeyExW(
        HKEY_CURRENT_USER,
        kPersonalizeRegSubKey,
        0,
        KEY_READ | KEY_NOTIFY,
        key.Put()
    );
    if (openRes != ERROR_SUCCESS || !key) {
        LogWarn(
            "ThemeSensor",
            "RegOpenKeyExW(KEY_NOTIFY) failed: " +
                Logger::FormatWin32Error(static_cast<unsigned long>(openRes)) +
                "; relying on WM_SETTINGCHANGE fallback."
        );
        return;
    }

    UniqueHandle regEvent(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!regEvent) {
        LogError(
            "ThemeSensor",
            "CreateEventW(regEvent) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return;
    }

    LogInfo("ThemeSensor", "Registry watcher active for HKCU\\...\\Themes\\Personalize.");

    HANDLE waitHandles[2] = {stopEvent_.Get(), regEvent.Get()};

    while (true) {
        const LONG notifyRes = ::RegNotifyChangeKeyValue(
            key.Get(),
            FALSE,
            REG_NOTIFY_CHANGE_LAST_SET,
            regEvent.Get(),
            TRUE
        );
        if (notifyRes != ERROR_SUCCESS) {
            LogWarn(
                "ThemeSensor",
                "RegNotifyChangeKeyValue failed: " +
                    Logger::FormatWin32Error(static_cast<unsigned long>(notifyRes)) +
                    "; stopping registry watch loop."
            );
            break;
        }

        const DWORD waitRes = ::WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
        if (waitRes == WAIT_OBJECT_0) {
            break; // Stop requested
        }
        if (waitRes == WAIT_OBJECT_0 + 1) {
            if (RefreshNow() && notifyHwnd_ != nullptr && notifyMsg_ != 0) {
                ::PostMessageW(
                    notifyHwnd_,
                    notifyMsg_,
                    static_cast<WPARAM>(isLightTheme_.load(std::memory_order_acquire) ? 1 : 0),
                    0
                );
            }
            continue;
        }

        LogWarn(
            "ThemeSensor",
            "WaitForMultipleObjects returned unexpected code " + std::to_string(waitRes) +
                " (" + Logger::FormatWin32Error(::GetLastError()) + ")."
        );
        break;
    }
}

} // namespace tintide::sensors
