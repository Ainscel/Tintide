#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>

namespace tintide::ui {

struct UiThemePalette {
    D2D1_COLOR_F windowBg{};
    D2D1_COLOR_F cardBg{};
    D2D1_COLOR_F cardHeaderHover{};
    D2D1_COLOR_F border{};
    D2D1_COLOR_F divider{};
    D2D1_COLOR_F itemHover{};
    D2D1_COLOR_F itemPressed{};
    D2D1_COLOR_F textPrimary{};
    D2D1_COLOR_F textSecondary{};
    D2D1_COLOR_F textMuted{};
    D2D1_COLOR_F accent{};
    D2D1_COLOR_F accentHover{};
    D2D1_COLOR_F accentText{};
    D2D1_COLOR_F trackBg{};
    D2D1_COLOR_F switchOffBg{};
    D2D1_COLOR_F switchThumb{};
    D2D1_COLOR_F segBg{};
    D2D1_COLOR_F segActiveBg{};
    D2D1_COLOR_F resetActive{};
    D2D1_COLOR_F resetMuted{};
    D2D1_COLOR_F dangerHoverBg{};
    D2D1_COLOR_F dangerText{};
    D2D1_COLOR_F scrollbarThumb{};
    COLORREF dwmCaptionColor = RGB(28, 32, 39);
    COLORREF dwmBorderColor = RGB(52, 58, 68);
};

inline D2D1_COLOR_F Rgba(std::uint8_t r, std::uint8_t g, std::uint8_t b, float a = 1.0f) noexcept {
    return D2D1::ColorF(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        a
    );
}

inline UiThemePalette GetThemePalette(bool lightTheme) noexcept {
    if (!lightTheme) {
        UiThemePalette p{};
        p.windowBg        = Rgba(24, 27, 33);
        p.cardBg          = Rgba(33, 37, 45);
        p.cardHeaderHover = Rgba(41, 46, 56);
        p.border          = Rgba(255, 255, 255, 0.085f);
        p.divider         = Rgba(255, 255, 255, 0.075f);
        p.itemHover       = Rgba(255, 255, 255, 0.075f);
        p.itemPressed     = Rgba(255, 255, 255, 0.12f);
        p.textPrimary     = Rgba(242, 245, 249);
        p.textSecondary   = Rgba(168, 177, 192);
        p.textMuted       = Rgba(118, 127, 142);
        p.accent          = Rgba(88, 166, 238);
        p.accentHover     = Rgba(108, 179, 244);
        p.accentText      = Rgba(14, 20, 28);
        p.trackBg         = Rgba(255, 255, 255, 0.14f);
        p.switchOffBg     = Rgba(255, 255, 255, 0.14f);
        p.switchThumb     = Rgba(246, 248, 252);
        p.segBg           = Rgba(22, 25, 31);
        p.segActiveBg     = Rgba(62, 128, 192, 0.92f);
        p.resetActive     = Rgba(122, 186, 244);
        p.resetMuted      = Rgba(255, 255, 255, 0.16f);
        p.dangerHoverBg   = Rgba(226, 86, 86, 0.18f);
        p.dangerText      = Rgba(246, 132, 132);
        p.scrollbarThumb  = Rgba(255, 255, 255, 0.22f);
        p.dwmCaptionColor = RGB(24, 27, 33);
        p.dwmBorderColor  = RGB(54, 60, 72);
        return p;
    }

    UiThemePalette p{};
    p.windowBg        = Rgba(243, 245, 248);
    p.cardBg          = Rgba(255, 255, 255);
    p.cardHeaderHover = Rgba(246, 248, 251);
    p.border          = Rgba(15, 23, 42, 0.09f);
    p.divider         = Rgba(15, 23, 42, 0.08f);
    p.itemHover       = Rgba(15, 23, 42, 0.055f);
    p.itemPressed     = Rgba(15, 23, 42, 0.10f);
    p.textPrimary     = Rgba(24, 30, 40);
    p.textSecondary   = Rgba(92, 102, 118);
    p.textMuted       = Rgba(142, 152, 168);
    p.accent          = Rgba(32, 116, 204);
    p.accentHover     = Rgba(24, 100, 182);
    p.accentText      = Rgba(255, 255, 255);
    p.trackBg         = Rgba(15, 23, 42, 0.12f);
    p.switchOffBg     = Rgba(15, 23, 42, 0.16f);
    p.switchThumb     = Rgba(255, 255, 255);
    p.segBg           = Rgba(236, 240, 245);
    p.segActiveBg     = Rgba(32, 116, 204);
    p.resetActive     = Rgba(32, 116, 204);
    p.resetMuted      = Rgba(15, 23, 42, 0.16f);
    p.dangerHoverBg   = Rgba(212, 54, 54, 0.11f);
    p.dangerText      = Rgba(196, 48, 48);
    p.scrollbarThumb  = Rgba(15, 23, 42, 0.22f);
    p.dwmCaptionColor = RGB(243, 245, 248);
    p.dwmBorderColor  = RGB(208, 214, 224);
    return p;
}

inline void ApplyWin11WindowChrome(HWND hwnd, bool lightTheme, bool isPopup) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    const UiThemePalette pal = GetThemePalette(lightTheme);
    const BOOL darkMode = lightTheme ? FALSE : TRUE;
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
    constexpr DWORD kDwmwaWindowCornerPreference = 33;
    constexpr DWORD kDwmwaBorderColor = 34;
    constexpr DWORD kDwmwaCaptionColor = 35;
    constexpr DWORD kDwmwcpRound = 2;

    ::DwmSetWindowAttribute(hwnd, kDwmwaUseImmersiveDarkMode, &darkMode, sizeof(darkMode));
    const DWORD cornerPref = kDwmwcpRound;
    ::DwmSetWindowAttribute(hwnd, kDwmwaWindowCornerPreference, &cornerPref, sizeof(cornerPref));
    const COLORREF borderColor = pal.dwmBorderColor;
    ::DwmSetWindowAttribute(hwnd, kDwmwaBorderColor, &borderColor, sizeof(borderColor));

    if (!isPopup) {
        const COLORREF captionColor = pal.dwmCaptionColor;
        ::DwmSetWindowAttribute(hwnd, kDwmwaCaptionColor, &captionColor, sizeof(captionColor));
    }
}

// Draws a crisp counter-clockwise reset/undo arrow icon centered at (cx, cy).
inline void DrawResetIcon(
    ID2D1RenderTarget* rt,
    ID2D1Factory* factory,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float radius
) {
    if (rt == nullptr || factory == nullptr || brush == nullptr) {
        return;
    }

    Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(geo.GetAddressOf())) || !geo) {
        return;
    }
    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(sink.GetAddressOf())) || !sink) {
        return;
    }

    // Arc from ~210 deg clockwise to ~130 deg (leaving a clean top-left gap for the arrowhead).
    constexpr float kDegToRad = 3.14159265f / 180.0f;
    const float startAngle = -140.0f * kDegToRad;
    const float endAngle = 140.0f * kDegToRad;
    const D2D1_POINT_2F startPt = D2D1::Point2F(cx + radius * std::cos(startAngle), cy + radius * std::sin(startAngle));
    const D2D1_POINT_2F endPt = D2D1::Point2F(cx + radius * std::cos(endAngle), cy + radius * std::sin(endAngle));

    sink->BeginFigure(startPt, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(
        endPt,
        D2D1::SizeF(radius, radius),
        0.0f,
        D2D1_SWEEP_DIRECTION_CLOCKWISE,
        D2D1_ARC_SIZE_LARGE
    ));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();

    rt->DrawGeometry(geo.Get(), brush, 1.45f);

    // Small crisp arrowhead pointing counter-clockwise at startPt (upper-left).
    const float arrowLen = radius * 0.62f;
    const D2D1_POINT_2F tip = D2D1::Point2F(startPt.x - 0.5f, startPt.y + 0.5f);
    rt->DrawLine(tip, D2D1::Point2F(tip.x + arrowLen, tip.y - 0.3f), brush, 1.45f);
    rt->DrawLine(tip, D2D1::Point2F(tip.x + 0.2f, tip.y - arrowLen), brush, 1.45f);
}

inline void DrawChevronIcon(
    ID2D1RenderTarget* rt,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize,
    bool expanded
) {
    if (rt == nullptr || brush == nullptr) {
        return;
    }
    if (expanded) {
        rt->DrawLine(D2D1::Point2F(cx - halfSize, cy - halfSize * 0.45f), D2D1::Point2F(cx, cy + halfSize * 0.55f), brush, 1.6f);
        rt->DrawLine(D2D1::Point2F(cx, cy + halfSize * 0.55f), D2D1::Point2F(cx + halfSize, cy - halfSize * 0.45f), brush, 1.6f);
    } else {
        rt->DrawLine(D2D1::Point2F(cx - halfSize * 0.45f, cy - halfSize), D2D1::Point2F(cx + halfSize * 0.55f, cy), brush, 1.6f);
        rt->DrawLine(D2D1::Point2F(cx + halfSize * 0.55f, cy), D2D1::Point2F(cx - halfSize * 0.45f, cy + halfSize), brush, 1.6f);
    }
}

inline void DrawPauseOrPlayIcon(
    ID2D1RenderTarget* rt,
    ID2D1Factory* factory,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize,
    bool isPaused
) {
    if (rt == nullptr || brush == nullptr) {
        return;
    }
    if (!isPaused) {
        // Twin vertical pause bars
        const float barW = halfSize * 0.42f;
        const float gap = halfSize * 0.34f;
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx - gap - barW, cy - halfSize, cx - gap, cy + halfSize), 1.0f, 1.0f),
            brush
        );
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx + gap, cy - halfSize, cx + gap + barW, cy + halfSize), 1.0f, 1.0f),
            brush
        );
        return;
    }

    if (factory == nullptr) {
        return;
    }
    Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(geo.GetAddressOf())) || !geo) {
        return;
    }
    Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(sink.GetAddressOf())) || !sink) {
        return;
    }
    sink->BeginFigure(D2D1::Point2F(cx - halfSize * 0.65f, cy - halfSize), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(cx + halfSize * 0.90f, cy));
    sink->AddLine(D2D1::Point2F(cx - halfSize * 0.65f, cy + halfSize));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->FillGeometry(geo.Get(), brush);
}

inline void DrawSlidersIcon(
    ID2D1RenderTarget* rt,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize
) {
    if (rt == nullptr || brush == nullptr) {
        return;
    }
    const float yTop = cy - halfSize * 0.55f;
    const float yBot = cy + halfSize * 0.55f;
    rt->DrawLine(D2D1::Point2F(cx - halfSize, yTop), D2D1::Point2F(cx + halfSize, yTop), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(cx - halfSize, yBot), D2D1::Point2F(cx + halfSize, yBot), brush, 1.4f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - halfSize * 0.30f, yTop), 2.2f, 2.2f), brush);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + halfSize * 0.35f, yBot), 2.2f, 2.2f), brush);
}

inline void DrawExitIcon(
    ID2D1RenderTarget* rt,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize
) {
    if (rt == nullptr || brush == nullptr) {
        return;
    }
    // Left open door bracket
    const float l = cx - halfSize;
    const float t = cy - halfSize * 0.9f;
    const float b = cy + halfSize * 0.9f;
    const float m = cx - halfSize * 0.1f;
    rt->DrawLine(D2D1::Point2F(m, t), D2D1::Point2F(l, t), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(l, t), D2D1::Point2F(l, b), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(l, b), D2D1::Point2F(m, b), brush, 1.4f);

    // Rightward arrow
    const float r = cx + halfSize;
    rt->DrawLine(D2D1::Point2F(cx - halfSize * 0.25f, cy), D2D1::Point2F(r, cy), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(r - halfSize * 0.55f, cy - halfSize * 0.50f), D2D1::Point2F(r, cy), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(r - halfSize * 0.55f, cy + halfSize * 0.50f), D2D1::Point2F(r, cy), brush, 1.4f);
}

} // namespace tintide::ui
