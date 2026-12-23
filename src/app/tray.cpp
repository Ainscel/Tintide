#include "app/tray.hpp"

#include "app/resource.h"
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

// Porter-Duff source-over in straight alpha
RgbaF CompositeOver(const RgbaF& dst, float sr, float sg, float sb, float sa) noexcept {
    const float a = Clamp01(sa);
    const float outA = a + dst.a * (1.0f - a);
    if (outA <= 1e-5f) {
        return RgbaF{};
    }
    RgbaF out{};
    out.r = (sr * a + dst.r * dst.a * (1.0f - a)) / outA;
    out.g = (sg * a + dst.g * dst.a * (1.0f - a)) / outA;
    out.b = (sb * a + dst.b * dst.a * (1.0f - a)) / outA;
    out.a = outA;
    return out;
}

UniqueIcon LoadAppIconForSize(int sizePx) {
    const int size = std::clamp(sizePx, 16, 64);
    HINSTANCE hInst = ::GetModuleHandleW(nullptr);
    HICON raw = static_cast<HICON>(::LoadImageW(
        hInst,
        MAKEINTRESOURCEW(IDI_TINTIDE_APP),
        IMAGE_ICON,
        size,
        size,
        LR_DEFAULTCOLOR
    ));
    if (raw == nullptr) {
        LogError(
            "Tray",
            "LoadImageW(IDI_TINTIDE_APP, " + std::to_string(size) + "px) failed: " +
                Logger::FormatWin32Error(::GetLastError())
        );
        return {};
    }
    return UniqueIcon(raw);
}

// Samples a compact circular pause badge in the bottom-right corner of the icon.
RgbaF SamplePauseBadgePixel(float u, float v) noexcept {
    // u, v in [-1, 1]; badge centered near bottom-right corner
    constexpr float kCx = 0.48f;
    constexpr float kCy = 0.48f;
    constexpr float kRadius = 0.46f;
    const float dx = u - kCx;
    const float dy = v - kCy;
    const float dist = std::sqrt(dx * dx + dy * dy);
    const float aa = 0.09f;

    const float badgeAlpha = 1.0f - Smoothstep(kRadius - aa, kRadius + aa, dist);
    if (badgeAlpha <= 0.001f) {
        return RgbaF{};
    }

    // Dark slate circular badge with subtle light rim for contrast on both light/dark taskbars
    RgbaF col{0.19f, 0.25f, 0.34f, badgeAlpha};
    const float rim = Smoothstep(kRadius - 0.14f, kRadius - 0.05f, dist) *
                      (1.0f - Smoothstep(kRadius - 0.02f, kRadius + 0.04f, dist));
    col.r = col.r * (1.0f - rim * 0.45f) + 0.90f * (rim * 0.45f);
    col.g = col.g * (1.0f - rim * 0.45f) + 0.94f * (rim * 0.45f);
    col.b = col.b * (1.0f - rim * 0.45f) + 0.98f * (rim * 0.45f);

    // Crisp twin vertical pause bars inside the badge
    const float leftBar = RoundedBoxSdf(dx + 0.115f, dy, 0.062f, 0.20f, 0.03f);
    const float rightBar = RoundedBoxSdf(dx - 0.115f, dy, 0.062f, 0.20f, 0.03f);
    const float pauseMask = 1.0f - Smoothstep(-0.055f, 0.055f, std::min(leftBar, rightBar));
    col.r = col.r * (1.0f - pauseMask) + 0.98f * pauseMask;
    col.g = col.g * (1.0f - pauseMask) + 0.99f * pauseMask;
    col.b = col.b * (1.0f - pauseMask) + 1.00f * pauseMask;
    return col;
}

UniqueIcon CreatePausedTrayIconFromBase(HICON baseIcon, int sizePx) {
    if (baseIcon == nullptr) {
        return {};
    }

    const int size = std::clamp(sizePx, 16, 64);

    ICONINFO srcInfo{};
    if (!::GetIconInfo(baseIcon, &srcInfo)) {
        LogError("Tray", "GetIconInfo(baseIcon) failed: " + Logger::FormatWin32Error(::GetLastError()));
        return {};
    }
    UniqueGdiObject srcColorBmp(srcInfo.hbmColor);
    UniqueGdiObject srcMaskBmp(srcInfo.hbmMask);
    if (!srcColorBmp) {
        LogError("Tray", "GetIconInfo returned null hbmColor for base tray icon.");
        return {};
    }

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

    BITMAPINFOHEADER readHdr{};
    readHdr.biSize = sizeof(readHdr);
    readHdr.biWidth = size;
    readHdr.biHeight = -size; // top-down
    readHdr.biPlanes = 1;
    readHdr.biBitCount = 32;
    readHdr.biCompression = BI_RGB;

    const int copiedLines = (rawColorBmp != nullptr && bits != nullptr && screenDc != nullptr)
        ? ::GetDIBits(
              screenDc,
              static_cast<HBITMAP>(srcColorBmp.Get()),
              0,
              static_cast<UINT>(size),
              bits,
              reinterpret_cast<BITMAPINFO*>(&readHdr),
              DIB_RGB_COLORS
          )
        : 0;

    if (screenDc != nullptr) {
        ::ReleaseDC(nullptr, screenDc);
    }

    UniqueGdiObject colorBmp(rawColorBmp);
    if (!colorBmp || bits == nullptr) {
        LogError("Tray", "CreateDIBSection failed: " + Logger::FormatWin32Error(::GetLastError()));
        return {};
    }
    if (copiedLines == 0) {
        LogError("Tray", "GetDIBits(srcColorBmp) failed: " + Logger::FormatWin32Error(::GetLastError()));
        return {};
    }

    auto* pixels = static_cast<std::uint32_t*>(bits);
    const float invSize = 1.0f / static_cast<float>(size);
    constexpr float kSubOffsets[2] = {0.25f, 0.75f};

    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const std::uint32_t px = pixels[y * size + x];
            const float b = static_cast<float>(px & 0xFFu) / 255.0f;
            const float g = static_cast<float>((px >> 8u) & 0xFFu) / 255.0f;
            const float r = static_cast<float>((px >> 16u) & 0xFFu) / 255.0f;
            const float a = static_cast<float>((px >> 24u) & 0xFFu) / 255.0f;

            // Desaturate and gently dim the brand mark to signal paused state
            const float luma = 0.299f * r + 0.587f * g + 0.114f * b;
            RgbaF dst{};
            dst.r = Clamp01(luma * 0.75f + r * 0.25f);
            dst.g = Clamp01(luma * 0.75f + g * 0.25f);
            dst.b = Clamp01(luma * 0.75f + b * 0.25f);
            dst.a = Clamp01(a * 0.78f);

            // 2x2 supersampled corner pause badge
            float sumR = 0.0f;
            float sumG = 0.0f;
            float sumB = 0.0f;
            float sumA = 0.0f;
            for (float sy : kSubOffsets) {
                for (float sx : kSubOffsets) {
                    const float u = ((static_cast<float>(x) + sx) * invSize) * 2.0f - 1.0f;
                    const float v = ((static_cast<float>(y) + sy) * invSize) * 2.0f - 1.0f;
                    const RgbaF badge = SamplePauseBadgePixel(u, v);
                    sumR += badge.r * badge.a;
                    sumG += badge.g * badge.a;
                    sumB += badge.b * badge.a;
                    sumA += badge.a;
                }
            }
            const float badgeA = Clamp01(sumA * 0.25f);
            if (badgeA > 1e-4f) {
                dst = CompositeOver(
                    dst,
                    Clamp01(sumR / sumA),
                    Clamp01(sumG / sumA),
                    Clamp01(sumB / sumA),
                    badgeA
                );
            }

            const auto outB = static_cast<std::uint32_t>(std::lround(dst.b * 255.0f));
            const auto outG = static_cast<std::uint32_t>(std::lround(dst.g * 255.0f));
            const auto outR = static_cast<std::uint32_t>(std::lround(dst.r * 255.0f));
            const auto outA = static_cast<std::uint32_t>(std::lround(dst.a * 255.0f));
            pixels[y * size + x] = (outA << 24u) | (outR << 16u) | (outG << 8u) | outB;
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
        LogError("Tray", "CreateIconIndirect(paused) failed: " + Logger::FormatWin32Error(::GetLastError()));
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

template <std::size_t N>
void CopyWideText(wchar_t (&dst)[N], const wchar_t* src) noexcept {
    if (src == nullptr) {
        dst[0] = L'\0';
        return;
    }
    std::size_t i = 0;
    while (i + 1 < N && src[i] != L'\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = L'\0';
}

} // namespace

bool TrayIcon::Initialize(HWND hostHwnd, UINT callbackMsg, UINT dpi, bool lightTheme, TrayCallbacks callbacks) {
    Shutdown();

    hostHwnd_ = hostHwnd;
    callbackMsg_ = callbackMsg;
    dpi_ = (dpi >= 96u) ? dpi : 96u;
    lightTheme_ = lightTheme;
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
    popupMenu_.Dismiss();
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
    availableUpdateTag_.clear();
    hostHwnd_ = nullptr;
    callbackMsg_ = 0;
    callbacks_ = {};
}

void TrayIcon::RebuildIconsForDpi(UINT dpi) {
    const int iconSize = QuerySmallIconSizeForDpi(dpi);
    UniqueIcon freshActive = LoadAppIconForSize(iconSize);
    UniqueIcon freshPaused = freshActive
        ? CreatePausedTrayIconFromBase(freshActive.Get(), iconSize)
        : UniqueIcon{};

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
    const std::wstring tipText = BuildTooltipText();
    CopyTipText(nid, tipText.c_str());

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
    const std::wstring tipText = BuildTooltipText();
    CopyTipText(nid, tipText.c_str());

    if (!::Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        LogWarn("Tray", "Shell_NotifyIconW(NIM_MODIFY) failed: " + Logger::FormatWin32Error(::GetLastError()));
        return false;
    }
    return true;
}

std::wstring TrayIcon::BuildTooltipText() const {
    if (!availableUpdateTag_.empty()) {
        if (paused_) {
            return L"Tintide — 已暂停（发现新版本 " + availableUpdateTag_ + L"）";
        }
        return L"Tintide — 发现新版本 " + availableUpdateTag_;
    }
    return paused_ ? L"Tintide — 已暂停" : L"Tintide";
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

void TrayIcon::SetAvailableUpdateVersion(const std::wstring& versionTag) {
    if (availableUpdateTag_ == versionTag) {
        return;
    }
    availableUpdateTag_ = versionTag;
    UpdateShellIconAndTip();
}

bool TrayIcon::ShowUpdateNotification(const std::wstring& versionTag) {
    if (!installed_ || hostHwnd_ == nullptr || versionTag.empty()) {
        return false;
    }

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hostHwnd_;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_INFO;
    nid.hIcon = paused_
        ? (pausedIcon_ ? pausedIcon_.Get() : ::LoadIconW(nullptr, IDI_APPLICATION))
        : (activeIcon_ ? activeIcon_.Get() : ::LoadIconW(nullptr, IDI_APPLICATION));
    const std::wstring tipText = BuildTooltipText();
    CopyTipText(nid, tipText.c_str());

    const std::wstring title = L"Tintide 发现新版本";
    const std::wstring body = L"新版本 " + versionTag + L" 已发布，点击前往「关于」页面一键更新。";
    CopyWideText(nid.szInfoTitle, title.c_str());
    CopyWideText(nid.szInfo, body.c_str());
    nid.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;

    if (!::Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        LogWarn(
            "Tray",
            "Shell_NotifyIconW(NIM_MODIFY, NIF_INFO) failed for update notification " +
                Logger::WideToUtf8(versionTag) + ": " + Logger::FormatWin32Error(::GetLastError())
        );
        return false;
    }
    LogInfo("Tray", "Displayed system update notification for " + Logger::WideToUtf8(versionTag) + ".");
    return true;
}

void TrayIcon::SetLightTheme(bool lightTheme) {
    lightTheme_ = lightTheme;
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
            popupMenu_.Dismiss();
            if (callbacks_.onOpenSettings) {
                callbacks_.onOpenSettings();
            }
            return true;
        }
        case NIN_BALLOONUSERCLICK: {
            popupMenu_.Dismiss();
            if (callbacks_.onOpenUpdateSettings) {
                callbacks_.onOpenUpdateSettings();
            } else if (callbacks_.onOpenSettings) {
                callbacks_.onOpenSettings();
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

    TrayMenuCallbacks menuCallbacks{};
    menuCallbacks.onTogglePause = callbacks_.onTogglePause;
    menuCallbacks.onOpenSettings = callbacks_.onOpenSettings;
    menuCallbacks.onExit = callbacks_.onExit;
    popupMenu_.Show(hostHwnd_, anchorPt, paused_, lightTheme_, std::move(menuCallbacks));
}

} // namespace tintide
