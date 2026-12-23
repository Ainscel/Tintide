#pragma once

#include "app/tray_menu.hpp"
#include "core/raii.hpp"

#include <Windows.h>

#include <functional>
#include <string>

namespace tintide {

struct TrayCallbacks {
    std::function<void()> onOpenSettings;       // Left-click tray icon & "设置" menu item
    std::function<void()> onOpenUpdateSettings; // Clicking update toast notification
    std::function<void()> onTogglePause;        // "暂停渲染 / 恢复渲染"
    std::function<void()> onExit;               // "退出"
};

// Minimal native Win32 system tray icon (NOTIFYICON_VERSION_4) with DPI-aware
// resource-backed icons, paused-state badge derivation, TaskbarCreated auto-rebuild,
// and Direct2D Win11 popup menu.
class TrayIcon {
public:
    TrayIcon() = default;
    ~TrayIcon() { Shutdown(); }

    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    bool Initialize(HWND hostHwnd, UINT callbackMsg, UINT dpi, bool lightTheme, TrayCallbacks callbacks);
    void Shutdown();

    bool Rebuild();
    void SetPaused(bool paused);
    void SetAvailableUpdateVersion(const std::wstring& versionTag);
    bool ShowUpdateNotification(const std::wstring& versionTag);
    void SetLightTheme(bool lightTheme);
    void UpdateDpi(UINT dpi);

    // Returns true if the message was handled by the tray icon.
    bool HandleCallbackMessage(WPARAM wParam, LPARAM lParam);

    [[nodiscard]] bool IsActive() const noexcept { return installed_; }
    [[nodiscard]] bool IsPaused() const noexcept { return paused_; }

private:
    void RebuildIconsForDpi(UINT dpi);
    bool AddIconToShell();
    bool UpdateShellIconAndTip();
    [[nodiscard]] std::wstring BuildTooltipText() const;
    void ShowContextMenu(POINT anchorPt);

    HWND hostHwnd_ = nullptr;
    UINT callbackMsg_ = 0;
    UINT dpi_ = 96;
    bool installed_ = false;
    bool paused_ = false;
    bool lightTheme_ = false;
    std::wstring availableUpdateTag_;

    UniqueIcon activeIcon_;
    UniqueIcon pausedIcon_;
    TrayPopupMenu popupMenu_;
    TrayCallbacks callbacks_{};
};

} // namespace tintide
