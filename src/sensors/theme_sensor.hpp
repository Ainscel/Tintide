#pragma once

#include "core/raii.hpp"

#include <atomic>
#include <thread>

namespace tintide::sensors {

// Event-driven zero-polling watcher for
// HKCU\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize\SystemUsesLightTheme.
// Posts notifyMsg to notifyHwnd whenever the taskbar foreground text mode switches
// between white text (dark taskbar, 0) and dark text (light taskbar, 1).
class ThemeSensor {
public:
    ThemeSensor() = default;
    ~ThemeSensor() { Stop(); }

    ThemeSensor(const ThemeSensor&) = delete;
    ThemeSensor& operator=(const ThemeSensor&) = delete;

    static bool QuerySystemUsesLightTheme();

    bool Start(HWND notifyHwnd, UINT notifyMsg);
    void Stop();

    // Synchronous refresh (e.g. WM_SETTINGCHANGE "ImmersiveColorSet" fallback).
    // Returns true if the theme state changed.
    bool RefreshNow();

    [[nodiscard]] bool IsLightTheme() const noexcept {
        return isLightTheme_.load(std::memory_order_acquire);
    }

private:
    void WatchThreadLoop();

    HWND notifyHwnd_ = nullptr;
    UINT notifyMsg_ = 0;
    std::atomic<bool> isLightTheme_{false};
    UniqueHandle stopEvent_;
    std::jthread watchThread_;
};

} // namespace tintide::sensors
