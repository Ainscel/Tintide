#include "app/tray.hpp"

#include "core/logger.hpp"

#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace tintide {

namespace {

constexpr UINT kTrayIconId = 1;
constexpr UINT kCmdTogglePause = 1001;
constexpr UINT kCmdOpenConfig = 1002;
constexpr UINT kCmdOpenLogs = 1003;
constexpr UINT kCmdExit = 1004;

float Clamp01(float v) noexcept {
    return std::clamp(v, 0.0f, 1.0f);
}

float Smoothstep(float e0, float e1, float x) noexcept {
    if (e1 <= e0) {
        return (x >= e1) ? 1.0f : 0.0f;
    }
    const float t = Clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

float RoundedBoxSdf(float px, float py, float halfW, float halfH, float radius) noexcept {
    const float qx = std::abs(px) - (halfW - radius);
    const float qy = std::abs(py) - (halfH - radius);
    const float outX = std::max(qx, 0.0f);
    const float outY = std::max(qy, 0.0f);
    return std::sqrt(outX * outX + outY * outY) + std::min(std::max(qx, qy), 0.0f) - radius;
}

struct RgbaF {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 0.0f;
};

void BlendOver(RgbaF& dst, float sr, float sg, float sb, float sa) noexcept {
    const float a = Clamp01(sa);
    dst.r = dst.r * (1.0f - a) + sr * a;
    dst.g = dst.g * (1.0f - a) + sg * a;
    dst.b = dst.b * (1.0f - a) + sb * a;
}

RgbaF SampleBrandIconPixel(float u, float v, bool paused) noexcept {
    // u, v in [-1, 1], with +v pointing downward in bitmap coordinates
    const float badgeSdf = RoundedBoxSdf(u, v, 0.88f, 0.88f, 0.34f);
    const float aaWidth = 0.09f;
    const float badgeAlpha = 1.0f - Smoothstep(-aaWidth, aaWidth, badgeSdf);
    if (badgeAlpha <= 0.001f) {
        return RgbaF{};
    }

    const float gradT = Clamp01(0.5f - v * 0.5f); // 0 at bottom, 1 at top
    RgbaF col{};
    col.a = badgeAlpha;

    if (!paused) {
        // Deep ocean blue -> vibrant azure base
        col.r = 0.11f + 0.12f * gradT;
        col.g = 0.23f + 0.22f * gradT;
        col.b = 0.42f + 0.26f * gradT;

        // Lower sky-mist wave ribbon
        const float wave1Y = 0.24f + 0.18f * std::sin(u * 2.55f + 0.55f);
        const float d1 = std::abs(v - wave1Y);
        const float ribbon1 = 1.0f - Smoothstep(0.11f, 0.32f, d1);
        BlendOver(col, 0.44f, 0.76f, 0.94f, ribbon1 * 0.82f);

        // Warm peach accent along right swell
        const float peachX = Smoothstep(-0.15f, 0.75f, u);
        const float wavePeachY = 0.02f + 0.16f * std::sin(u * 2.2f - 0.85f);
        const float dPeach = std::abs(v - wavePeachY);
        const float ribbonPeach = (1.0f - Smoothstep(0.08f, 0.28f, dPeach)) * peachX;
        BlendOver(col, 0.94f, 0.72f, 0.63f, ribbonPeach * 0.78f);

        // Luminous pearl-white upper S-wave ribbon
        const float wave2Y = -0.22f + 0.20f * std::sin(u * 2.75f - 0.65f);
        const float d2 = std::abs(v - wave2Y);
        const float ribbon2 = 1.0f - Smoothstep(0.08f, 0.24f, d2);
        BlendOver(col, 0.97f, 0.985f, 1.0f, ribbon2 * 0.95f);

        // Crisp subtle border ring for readability on both dark and light taskbars
        const float rim = Smoothstep(-0.20f, -0.04f, badgeSdf) * (1.0f - Smoothstep(-0.02f, 0.06f, badgeSdf));
        BlendOver(col, 0.85f, 0.94f, 1.0f, rim * 0.38f);
    } else {
        // Muted slate-grey base when paused
        col.r = 0.24f + 0.08f * gradT;
        col.g = 0.28f + 0.09f * gradT;
        col.b = 0.34f + 0.10f * gradT;

        // Subtle muted wave hint in background
        const float waveY = 0.12f + 0.16f * std::sin(u * 2.6f);
        const float waveMask = 1.0f - Smoothstep(0.09f, 0.26f, std::abs(v - waveY));
        BlendOver(col, 0.48f, 0.56f, 0.66f, waveMask * 0.45f);

        // Crisp twin vertical pause bars
        const float leftBarSdf = RoundedBoxSdf(u + 0.24f, v, 0.13f, 0.42f, 0.06f);
        const float rightBarSdf = RoundedBoxSdf(u - 0.24f, v, 0.13f, 0.42f, 0.06f);
        const float pauseSdf = std::min(leftBarSdf, rightBarSdf);
        const float pauseMask = 1.0f - Smoothstep(-0.07f, 0.07f, pauseSdf);
        BlendOver(col, 0.92f, 0.95f, 0.98f, pauseMask * 0.96f);

        const float rim = Smoothstep(-0.20f, -0.04f, badgeSdf) * (1.0f - Smoothstep(-0.02f, 0.06f, badgeSdf));
        BlendOver(col, 0.80f, 0.85f, 0.90f, rim * 0.30f);
    }

    return col;
}

UniqueIcon CreateProgrammaticTrayIcon(int sizePx, bool paused) {
    const int size = std::clamp(sizePx, 16, 64);

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size; // top-down DIB
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;

    void* bits = nullptr;
    HDC screenDc = ::GetDC(nullptr);
    HBITMAP rawColorBmp = ::CreateDIBSection(
        screenDc,
        reinterpret_cast<const BITMAPINFO*>(&bi),
        DIB_RGB_COLORS,
        &bits,
        nullptr,
        0
    );
    if (screenDc != nullptr) {
        ::ReleaseDC(nullptr, screenDc);
    }
    UniqueGdiObject colorBmp(rawColorBmp);
    if (!colorBmp || bits == nullptr) {
        LogError("Tray", "CreateDIBSection failed: " + Logger::FormatWin32Error(::GetLastError()));
        return {};
    }

    auto* pixels = static_cast<std::uint32_t*>(bits);
    const float invSize = 1.0f / static_cast<float>(size);

    // 2x2 supersampling for crisp icons at 16/20/24/32 px
    constexpr float kSubOffsets[2] = {0.25f, 0.75f};
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            float sumR = 0.0f;
            float sumG = 0.0f;
            float sumB = 0.0f;
            float sumA = 0.0f;

            for (float sy : kSubOffsets) {
                for (float sx : kSubOffsets) {
                    const float u = ((static_cast<float>(x) + sx) * invSize) * 2.0f - 1.0f;
                    const float v = ((static_cast<float>(y) + sy) * invSize) * 2.0f - 1.0f;
                    const RgbaF sample = SampleBrandIconPixel(u, v, paused);
                    sumR += sample.r * sample.a;
                    sumG += sample.g * sample.a;
                    sumB += sample.b * sample.a;
                    sumA += sample.a;
                }
            }

            const float alpha = Clamp01(sumA * 0.25f);
            float outR = 0.0f;
            float outG = 0.0f;
            float outB = 0.0f;
            if (sumA > 1e-4f) {
                outR = Clamp01(sumR / sumA);
                outG = Clamp01(sumG / sumA);
                outB = Clamp01(sumB / sumA);
            }

            // Straight BGRA bytes in 32-bit DIB for CreateIconIndirect alpha icon
            const auto b = static_cast<std::uint32_t>(std::lround(outB * 255.0f));
            const auto g = static_cast<std::uint32_t>(std::lround(outG * 255.0f));
            const auto r = static_cast<std::uint32_t>(std::lround(outR * 255.0f));
            const auto a = static_cast<std::uint32_t>(std::lround(alpha * 255.0f));
            pixels[y * size + x] = (a << 24u) | (r << 16u) | (g << 8u) | b;
        }
    }

    UniqueGdiObject maskBmp(::CreateBitmap(size, size, 1, 1, nullptr));
    if (!maskBmp) {
        LogError("Tray", "CreateBitmap(mask) failed: " + Logger::FormatWin32Error(::GetLastError()));
        return {};
    }

    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmMask = static_cast<HBITMAP>(maskBmp.Get());
    iconInfo.hbmColor = static_cast<HBITMAP>(colorBmp.Get());

    UniqueIcon icon(::CreateIconIndirect(&iconInfo));
    if (!icon) {
        LogError("Tray", "CreateIconIndirect failed: " + Logger::FormatWin32Error(::GetLastError()));
    }
    return icon;
}

int QuerySmallIconSizeForDpi(UINT dpi) noexcept {
    const UINT safeDpi = (dpi >= 96u) ? dpi : 96u;
    const int cx = ::GetSystemMetricsForDpi(SM_CXSMICON, safeDpi);
    return (cx >= 16) ? cx : 16;
}

void CopyTipText(NOTIFYICONDATAW& nid, const wchar_t* text) noexcept {
    const std::size_t maxChars = std::size(nid.szTip) - 1;
    std::size_t i = 0;
    while (i < maxChars && text[i] != L'\0') {
        nid.szTip[i] = text[i];
        ++i;
    }
    nid.szTip[i] = L'\0';
}

} // namespace

bool TrayIcon::Initialize(HWND hostHwnd, UINT callbackMsg, UINT dpi, TrayCallbacks callbacks) {
    Shutdown();

    hostHwnd_ = hostHwnd;
    callbackMsg_ = callbackMsg;
    dpi_ = (dpi >= 96u) ? dpi : 96u;
    callbacks_ = std::move(callbacks);
    paused_ = false;

    RebuildIconsForDpi(dpi_);
    if (!AddIconToShell()) {
        return false;
    }

    LogInfo(
        "Tray",
        "Installed native system tray icon (NOTIFYICON_VERSION_4, size=" +
            std::to_string(QuerySmallIconSizeForDpi(dpi_)) + "px @ " +
            std::to_string(dpi_ * 100u / 96u) + "% DPI)."
    );
    return true;
}

void TrayIcon::Shutdown() {
    if (installed_ && hostHwnd_ != nullptr) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hostHwnd_;
        nid.uID = kTrayIconId;
        if (!::Shell_NotifyIconW(NIM_DELETE, &nid)) {
            LogWarn("Tray", "Shell_NotifyIconW(NIM_DELETE) returned FALSE during shutdown.");
        } else {
            LogInfo("Tray", "Removed system tray icon cleanly.");
        }
    }

    installed_ = false;
    activeIcon_.Reset();
    pausedIcon_.Reset();
    hostHwnd_ = nullptr;
    callbackMsg_ = 0;
    callbacks_ = {};
}

void TrayIcon::RebuildIconsForDpi(UINT dpi) {
    const int iconSize = QuerySmallIconSizeForDpi(dpi);
    UniqueIcon freshActive = CreateProgrammaticTrayIcon(iconSize, false);
    UniqueIcon freshPaused = CreateProgrammaticTrayIcon(iconSize, true);

    if (freshActive) {
        activeIcon_ = std::move(freshActive);
    }
    if (freshPaused) {
        pausedIcon_ = std::move(freshPaused);
    }
}

bool TrayIcon::AddIconToShell() {
    if (hostHwnd_ == nullptr) {
        return false;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hostHwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = callbackMsg_;
    nid.hIcon = paused_
        ? (pausedIcon_ ? pausedIcon_.Get() : ::LoadIconW(nullptr, IDI_APPLICATION))
        : (activeIcon_ ? activeIcon_.Get() : ::LoadIconW(nullptr, IDI_APPLICATION));
    CopyTipText(nid, paused_ ? L"Tintide — 已暂停" : L"Tintide");

    if (!::Shell_NotifyIconW(NIM_ADD, &nid)) {
        LogError("Tray", "Shell_NotifyIconW(NIM_ADD) failed: " + Logger::FormatWin32Error(::GetLastError()));
        installed_ = false;
        return false;
    }

    nid.uVersion = NOTIFYICON_VERSION_4;
    if (!::Shell_NotifyIconW(NIM_SETVERSION, &nid)) {
        LogWarn("Tray", "Shell_NotifyIconW(NIM_SETVERSION=4) returned FALSE.");
    }

    installed_ = true;
    return true;
}

bool TrayIcon::UpdateShellIconAndTip() {
    if (!installed_ || hostHwnd_ == nullptr) {
        return false;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hostHwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.hIcon = paused_
        ? (pausedIcon_ ? pausedIcon_.Get() : ::LoadIconW(nullptr, IDI_APPLICATION))
        : (activeIcon_ ? activeIcon_.Get() : ::LoadIconW(nullptr, IDI_APPLICATION));
    CopyTipText(nid, paused_ ? L"Tintide — 已暂停" : L"Tintide");

    if (!::Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        LogWarn("Tray", "Shell_NotifyIconW(NIM_MODIFY) failed: " + Logger::FormatWin32Error(::GetLastError()));
        return false;
    }
    return true;
}

bool TrayIcon::Rebuild() {
    if (hostHwnd_ == nullptr) {
        return false;
    }
    installed_ = false;
    const bool ok = AddIconToShell();
    if (ok) {
        LogInfo("Tray", "Rebuilt system tray icon after TaskbarCreated.");
    }
    return ok;
}

void TrayIcon::SetPaused(bool paused) {
    if (paused_ == paused) {
        return;
    }
    paused_ = paused;
    UpdateShellIconAndTip();
}

void TrayIcon::UpdateDpi(UINT dpi) {
    const UINT safeDpi = (dpi >= 96u) ? dpi : 96u;
    if (safeDpi == dpi_) {
        return;
    }
    dpi_ = safeDpi;
    RebuildIconsForDpi(dpi_);
    UpdateShellIconAndTip();
    LogInfo(
        "Tray",
        "Updated tray icon for DPI=" + std::to_string(dpi_) +
            " (size=" + std::to_string(QuerySmallIconSizeForDpi(dpi_)) + "px)."
    );
}

bool TrayIcon::HandleCallbackMessage(WPARAM wParam, LPARAM lParam) {
    const UINT evt = static_cast<UINT>(LOWORD(lParam));

    switch (evt) {
        case NIN_SELECT:
        case NIN_KEYSELECT: {
            if (callbacks_.onPrimaryAction) {
                callbacks_.onPrimaryAction();
            }
            return true;
        }
        case WM_CONTEXTMENU: {
            POINT pt{};
            if (!::GetCursorPos(&pt)) {
                pt.x = GET_X_LPARAM(wParam);
                pt.y = GET_Y_LPARAM(wParam);
            }
            ShowContextMenu(pt);
            return true;
        }
        default:
            return false;
    }
}

void TrayIcon::ShowContextMenu(POINT anchorPt) {
    if (hostHwnd_ == nullptr) {
        return;
    }

    UniqueMenu menu(::CreatePopupMenu());
    if (!menu) {
        LogError("Tray", "CreatePopupMenu failed: " + Logger::FormatWin32Error(::GetLastError()));
        return;
    }

    ::AppendMenuW(menu.Get(), MF_STRING, kCmdTogglePause, paused_ ? L"恢复渲染" : L"暂停渲染");
    ::AppendMenuW(menu.Get(), MF_STRING, kCmdOpenConfig, L"打开配置文件");
    ::AppendMenuW(menu.Get(), MF_STRING, kCmdOpenLogs, L"打开日志目录");
    ::AppendMenuW(menu.Get(), MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu.Get(), MF_STRING, kCmdExit, L"退出 Tintide");

    // Required Win32 pattern so clicking outside the popup menu dismisses it immediately.
    ::SetForegroundWindow(hostHwnd_);

    UINT flags = TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_RETURNCMD | TPM_BOTTOMALIGN;
    flags |= (::GetSystemMetrics(SM_MENUDROPALIGNMENT) != 0) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;

    const UINT cmd = static_cast<UINT>(
        ::TrackPopupMenuEx(menu.Get(), flags, anchorPt.x, anchorPt.y, hostHwnd_, nullptr)
    );
    ::PostMessageW(hostHwnd_, WM_NULL, 0, 0);

    switch (cmd) {
        case kCmdTogglePause:
            if (callbacks_.onTogglePause) {
                callbacks_.onTogglePause();
            }
            break;
        case kCmdOpenConfig:
            if (callbacks_.onOpenConfig) {
                callbacks_.onOpenConfig();
            }
            break;
        case kCmdOpenLogs:
            if (callbacks_.onOpenLogs) {
                callbacks_.onOpenLogs();
            }
            break;
        case kCmdExit:
            if (callbacks_.onExit) {
                callbacks_.onExit();
            }
            break;
        default:
            break;
    }
}

} // namespace tintide
