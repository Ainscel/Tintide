#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <functional>

namespace tintide {

struct TrayMenuCallbacks {
    std::function<void()> onTogglePause;
    std::function<void()> onOpenSettings;
    std::function<void()> onExit;
};

// Lightweight Direct2D/DirectWrite Win11-styled popup menu aligned with SettingsWindow.
// Created on demand and destroyed immediately upon dismiss (zero idle memory).
class TrayPopupMenu {
public:
    TrayPopupMenu() = default;
    ~TrayPopupMenu() { Dismiss(); }

    TrayPopupMenu(const TrayPopupMenu&) = delete;
    TrayPopupMenu& operator=(const TrayPopupMenu&) = delete;

    void Show(
        HWND ownerHwnd,
        POINT anchorScreenPt,
        bool isPaused,
        bool lightTheme,
        TrayMenuCallbacks callbacks
    );
    void Dismiss();
    [[nodiscard]] bool IsOpen() const noexcept { return hwnd_ != nullptr; }

private:
    static bool EnsureClassRegistered(HINSTANCE hInst);
    static LRESULT CALLBACK MenuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool EnsureGraphicsResources();
    void DiscardGraphicsResources();
    void Render();
    int HitTestItem(float dipX, float dipY) const noexcept;
    void TriggerItem(int index);

    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    bool isPaused_ = false;
    bool lightTheme_ = false;
    int hoveredIndex_ = -1;
    int pressedIndex_ = -1;
    bool mouseTracked_ = false;
    bool closing_ = false;

    TrayMenuCallbacks callbacks_{};

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> textFormat_;
};

} // namespace tintide
