#pragma once

#include "core/raii.hpp"

#include <Windows.h>

#include <functional>

namespace tintide {

struct TrayCallbacks {
    std::function<void()> onPrimaryAction; // Stage 1: open config.json; Stage 2: open Settings UI
    std::function<void()> onTogglePause;
    std::function<void()> onOpenConfig;
    std::function<void()> onOpenLogs;
    std::function<void()> onExit;
};

// Minimal native Win32 system tray icon (NOTIFYICON_VERSION_4) with programmatic
// DPI-aware anti-aliased icons (no external .ico asset dependency) and TaskbarCreated auto-rebuild.
class TrayIcon {
public:
    TrayIcon() = default;
    ~TrayIcon() { Shutdown(); }

    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    bool Initialize(HWND hostHwnd, UINT callbackMsg, UINT dpi, TrayCallbacks callbacks);
    void Shutdown();

    bool Rebuild();
    void SetPaused(bool paused);
    void UpdateDpi(UINT dpi);

    // Returns true if the message was handled by the tray icon.
    bool HandleCallbackMessage(WPARAM wParam, LPARAM lParam);

    [[nodiscard]] bool IsActive() const noexcept { return installed_; }
    [[nodiscard]] bool IsPaused() const noexcept { return paused_; }

private:
    void RebuildIconsForDpi(UINT dpi);
    bool AddIconToShell();
    bool UpdateShellIconAndTip();
    void ShowContextMenu(POINT anchorPt);

    HWND hostHwnd_ = nullptr;
    UINT callbackMsg_ = 0;
    UINT dpi_ = 96;
    bool installed_ = false;
    bool paused_ = false;

    UniqueIcon activeIcon_;
    UniqueIcon pausedIcon_;
    TrayCallbacks callbacks_{};
};

} // namespace tintide
