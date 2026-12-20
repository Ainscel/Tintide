#include "app/tray_menu.hpp"

#include "app/ui_theme.hpp"
#include "core/logger.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cmath>

namespace tintide {

namespace {

constexpr wchar_t kTrayMenuClass[] = L"TintideTrayPopupMenuWindow";

constexpr float kMenuWidthDip = 136.0f;
constexpr float kMenuPadDip = 6.0f;
constexpr float kItemHeightDip = 32.0f;
constexpr float kDividerHeightDip = 9.0f;
constexpr float kMenuHeightDip = kMenuPadDip * 2.0f + kItemHeightDip * 3.0f + kDividerHeightDip;

int DipToPx(float dip, UINT dpi) noexcept {
    return static_cast<int>(std::lround(dip * static_cast<float>(dpi) / 96.0f));
}

D2D1_RECT_F ItemRectDip(int index) noexcept {
    float top = kMenuPadDip;
    if (index == 0) {
        top = kMenuPadDip;
    } else if (index == 1) {
        top = kMenuPadDip + kItemHeightDip;
    } else {
        top = kMenuPadDip + kItemHeightDip * 2.0f + kDividerHeightDip;
    }
    return D2D1::RectF(kMenuPadDip, top, kMenuWidthDip - kMenuPadDip, top + kItemHeightDip);
}

} // namespace

bool TrayPopupMenu::EnsureClassRegistered(HINSTANCE hInst) {
    static bool registered = false;
    if (registered) {
        return true;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
    wc.lpfnWndProc = &TrayPopupMenu::MenuWndProc;
    wc.hInstance = hInst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kTrayMenuClass;
    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        LogError("TrayMenu", "RegisterClassExW failed: " + Logger::FormatWin32Error(::GetLastError()));
        return false;
    }
    registered = true;
    return true;
}

void TrayPopupMenu::Show(
    HWND ownerHwnd,
    POINT anchorScreenPt,
    bool isPaused,
    bool lightTheme,
    TrayMenuCallbacks callbacks
) {
    Dismiss();

    HINSTANCE hInst = ::GetModuleHandleW(nullptr);
    if (!EnsureClassRegistered(hInst)) {
        return;
    }

    isPaused_ = isPaused;
    lightTheme_ = lightTheme;
    callbacks_ = std::move(callbacks);
    hoveredIndex_ = -1;
    pressedIndex_ = -1;
    mouseTracked_ = false;
    closing_ = false;

    HMONITOR mon = ::MonitorFromPoint(anchorScreenPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT workArea{0, 0, 1920, 1040};
    if (mon != nullptr && ::GetMonitorInfoW(mon, &mi)) {
        workArea = mi.rcWork;
    }

    dpi_ = (ownerHwnd != nullptr) ? ::GetDpiForWindow(ownerHwnd) : 96u;
    if (dpi_ < 96u) {
        dpi_ = 96u;
    }

    const int widthPx = DipToPx(kMenuWidthDip, dpi_);
    const int heightPx = DipToPx(kMenuHeightDip, dpi_);
    const int marginPx = DipToPx(6.0f, dpi_);

    // Position popup to the top-right of the mouse cursor (clamped to monitor work area).
    int x = anchorScreenPt.x + DipToPx(2.0f, dpi_);
    int y = anchorScreenPt.y - heightPx - marginPx;

    if (x + widthPx > workArea.right - marginPx) {
        x = workArea.right - widthPx - marginPx;
    }
    if (x < workArea.left + marginPx) {
        x = workArea.left + marginPx;
    }
    if (y < workArea.top + marginPx) {
        y = anchorScreenPt.y + marginPx;
    }
    if (y + heightPx > workArea.bottom - marginPx) {
        y = workArea.bottom - heightPx - marginPx;
    }

    hwnd_ = ::CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kTrayMenuClass,
        L"",
        WS_POPUP,
        x,
        y,
        widthPx,
        heightPx,
        ownerHwnd,
        nullptr,
        hInst,
        this
    );
    if (hwnd_ == nullptr) {
        LogError("TrayMenu", "CreateWindowExW failed: " + Logger::FormatWin32Error(::GetLastError()));
        return;
    }

    ui::ApplyWin11WindowChrome(hwnd_, lightTheme_, true);
    ::ShowWindow(hwnd_, SW_SHOWNORMAL);
    ::SetForegroundWindow(hwnd_);
    ::SetFocus(hwnd_);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void TrayPopupMenu::Dismiss() {
    if (hwnd_ != nullptr) {
        closing_ = true;
        HWND target = hwnd_;
        hwnd_ = nullptr;
        ::DestroyWindow(target);
    }
    DiscardGraphicsResources();
    callbacks_ = {};
}

bool TrayPopupMenu::EnsureGraphicsResources() {
    if (hwnd_ == nullptr) {
        return false;
    }
    if (!d2dFactory_) {
        const HRESULT hr = ::D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            __uuidof(ID2D1Factory),
            nullptr,
            reinterpret_cast<void**>(d2dFactory_.ReleaseAndGetAddressOf())
        );
        if (FAILED(hr)) {
            LogError("TrayMenu", "D2D1CreateFactory failed: " + Logger::FormatHResult(hr));
            return false;
        }
    }
    if (!dwriteFactory_) {
        const HRESULT hr = ::DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwriteFactory_.ReleaseAndGetAddressOf())
        );
        if (FAILED(hr)) {
            LogError("TrayMenu", "DWriteCreateFactory failed: " + Logger::FormatHResult(hr));
            return false;
        }
    }
    if (!textFormat_) {
        const HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Microsoft YaHei UI",
            nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            12.0f,
            L"zh-CN",
            textFormat_.ReleaseAndGetAddressOf()
        );
        if (FAILED(hr)) {
            LogError("TrayMenu", "CreateTextFormat failed: " + Logger::FormatHResult(hr));
            return false;
        }
        textFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        textFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    }
    if (!renderTarget_) {
        RECT rc{};
        ::GetClientRect(hwnd_, &rc);
        const D2D1_SIZE_U pxSize = D2D1::SizeU(
            static_cast<UINT32>(std::max<LONG>(1, rc.right - rc.left)),
            static_cast<UINT32>(std::max<LONG>(1, rc.bottom - rc.top))
        );
        const HRESULT hr = d2dFactory_->CreateHwndRenderTarget(
            D2D1::RenderTargetProperties(),
            D2D1::HwndRenderTargetProperties(hwnd_, pxSize),
            renderTarget_.ReleaseAndGetAddressOf()
        );
        if (FAILED(hr)) {
            LogError("TrayMenu", "CreateHwndRenderTarget failed: " + Logger::FormatHResult(hr));
            return false;
        }
        renderTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
        renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    }
    return true;
}

void TrayPopupMenu::DiscardGraphicsResources() {
    renderTarget_.Reset();
    textFormat_.Reset();
    dwriteFactory_.Reset();
    d2dFactory_.Reset();
}

int TrayPopupMenu::HitTestItem(float dipX, float dipY) const noexcept {
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F r = ItemRectDip(i);
        if (dipX >= r.left && dipX <= r.right && dipY >= r.top && dipY <= r.bottom) {
            return i;
        }
    }
    return -1;
}

void TrayPopupMenu::TriggerItem(int index) {
    TrayMenuCallbacks cbs = callbacks_;
    Dismiss();
    if (index == 0 && cbs.onTogglePause) {
        cbs.onTogglePause();
    } else if (index == 1 && cbs.onOpenSettings) {
        cbs.onOpenSettings();
    } else if (index == 2 && cbs.onExit) {
        cbs.onExit();
    }
}

void TrayPopupMenu::Render() {
    if (!EnsureGraphicsResources()) {
        return;
    }

    const ui::UiThemePalette pal = ui::GetThemePalette(lightTheme_);

    renderTarget_->BeginDraw();
    renderTarget_->Clear(pal.contentBg);

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    renderTarget_->CreateSolidColorBrush(pal.textPrimary, brush.GetAddressOf());
    if (brush) {
        // Clean 1px neutral hairline border matching modern flat light style
        brush->SetColor(pal.divider);
        renderTarget_->DrawRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, kMenuWidthDip - 0.5f, kMenuHeightDip - 0.5f), 8.0f, 8.0f),
            brush.Get(),
            1.0f
        );

        const wchar_t* labels[3] = {
            isPaused_ ? L"恢复渲染" : L"暂停渲染",
            L"设置",
            L"退出"
        };

        for (int i = 0; i < 3; ++i) {
            const D2D1_RECT_F r = ItemRectDip(i);
            const bool isHovered = (hoveredIndex_ == i);
            const bool isPressed = (pressedIndex_ == i);
            const bool isExit = (i == 2);

            if (isHovered || isPressed) {
                brush->SetColor(isExit ? pal.dangerHoverBg : (isPressed ? pal.itemPressed : pal.itemHover));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, 6.0f, 6.0f), brush.Get());
            }

            const D2D1_COLOR_F iconFg = isExit
                ? (isHovered ? pal.dangerText : pal.textSecondary)
                : (isHovered ? pal.textPrimary : pal.textSecondary);
            const D2D1_COLOR_F textFg = (isExit && isHovered) ? pal.dangerText : pal.textPrimary;

            brush->SetColor(iconFg);
            const float iconCx = r.left + 15.0f;
            const float iconCy = (r.top + r.bottom) * 0.5f;
            if (i == 0) {
                ui::DrawPauseOrPlayIcon(renderTarget_.Get(), d2dFactory_.Get(), brush.Get(), iconCx, iconCy, 4.4f, isPaused_);
            } else if (i == 1) {
                ui::DrawSlidersIcon(renderTarget_.Get(), brush.Get(), iconCx, iconCy, 4.8f);
            } else {
                ui::DrawExitIcon(renderTarget_.Get(), brush.Get(), iconCx, iconCy, 4.6f);
            }

            brush->SetColor(textFg);
            const D2D1_RECT_F textRect = D2D1::RectF(r.left + 29.0f, r.top, r.right - 8.0f, r.bottom);
            renderTarget_->DrawTextW(
                labels[i],
                static_cast<UINT32>(::wcslen(labels[i])),
                textFormat_.Get(),
                textRect,
                brush.Get()
            );
        }

        // Subtle neutral 1px hairline divider above Exit
        const float divY = kMenuPadDip + kItemHeightDip * 2.0f + kDividerHeightDip * 0.5f;
        brush->SetColor(pal.rowDivider);
        renderTarget_->DrawLine(
            D2D1::Point2F(kMenuPadDip + 6.0f, divY),
            D2D1::Point2F(kMenuWidthDip - kMenuPadDip - 6.0f, divY),
            brush.Get(),
            1.0f
        );
    }

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        renderTarget_.Reset();
    }
}

LRESULT CALLBACK TrayPopupMenu::MenuWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    TrayPopupMenu* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<TrayPopupMenu*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<TrayPopupMenu*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TrayPopupMenu::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            ::BeginPaint(hwnd, &ps);
            Render();
            ::EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;

        case WM_MOUSEMOVE: {
            if (!mouseTracked_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                ::TrackMouseEvent(&tme);
                mouseTracked_ = true;
            }
            const float scale = 96.0f / static_cast<float>(dpi_);
            const int hit = HitTestItem(
                static_cast<float>(GET_X_LPARAM(lParam)) * scale,
                static_cast<float>(GET_Y_LPARAM(lParam)) * scale
            );
            if (hit != hoveredIndex_) {
                hoveredIndex_ = hit;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            mouseTracked_ = false;
            if (hoveredIndex_ != -1) {
                hoveredIndex_ = -1;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_LBUTTONDOWN: {
            const float scale = 96.0f / static_cast<float>(dpi_);
            pressedIndex_ = HitTestItem(
                static_cast<float>(GET_X_LPARAM(lParam)) * scale,
                static_cast<float>(GET_Y_LPARAM(lParam)) * scale
            );
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONUP: {
            const float scale = 96.0f / static_cast<float>(dpi_);
            const int hit = HitTestItem(
                static_cast<float>(GET_X_LPARAM(lParam)) * scale,
                static_cast<float>(GET_Y_LPARAM(lParam)) * scale
            );
            const int pressed = pressedIndex_;
            pressedIndex_ = -1;
            if (hit >= 0 && hit == pressed) {
                TriggerItem(hit);
            } else {
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                Dismiss();
                return 0;
            }
            if (wParam == VK_DOWN) {
                hoveredIndex_ = (hoveredIndex_ < 0 || hoveredIndex_ >= 2) ? 0 : (hoveredIndex_ + 1);
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wParam == VK_UP) {
                hoveredIndex_ = (hoveredIndex_ <= 0) ? 2 : (hoveredIndex_ - 1);
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wParam == VK_RETURN && hoveredIndex_ >= 0) {
                TriggerItem(hoveredIndex_);
                return 0;
            }
            return 0;

        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE && !closing_) {
                Dismiss();
            }
            return 0;

        case WM_NCDESTROY:
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            hwnd_ = nullptr;
            DiscardGraphicsResources();
            return 0;

        default:
            return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace tintide
