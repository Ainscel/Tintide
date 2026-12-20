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

// Clean Pure-White + Restrained Bright-Blue palette shared by SettingsWindow & TrayPopupMenu.
struct UiThemePalette {
    D2D1_COLOR_F windowBg{};        // Airy crisp white canvas
    D2D1_COLOR_F headerBg{};        // Pure white header/footer surface
    D2D1_COLOR_F cardBg{};          // Pure white card surface
    D2D1_COLOR_F cardHeaderHover{}; // Whisper-light bright blue hover tint
    D2D1_COLOR_F border{};          // Crisp restrained bright-blue fine outline
    D2D1_COLOR_F divider{};         // Fine bright-blue hairline divider
    D2D1_COLOR_F itemHover{};       // Soft bright-blue hover wash
    D2D1_COLOR_F itemPressed{};     // Slightly deeper bright-blue press wash
    D2D1_COLOR_F textPrimary{};     // Deep ink text
    D2D1_COLOR_F textSecondary{};   // Cool slate secondary text
    D2D1_COLOR_F textMuted{};       // Muted cool gray-blue hint text
    D2D1_COLOR_F accent{};          // Crisp bright blue primary accent
    D2D1_COLOR_F accentHover{};     // Deeper bright blue hover accent
    D2D1_COLOR_F accentSoftBg{};    // Soft bright-blue chip/pill fill
    D2D1_COLOR_F accentText{};      // Pure white text on bright-blue fill
    D2D1_COLOR_F trackBg{};         // Subtle bright-blue tinted slider track
    D2D1_COLOR_F switchOffBg{};     // Pure white / pale blue switch off track
    D2D1_COLOR_F switchThumb{};     // Pure white thumb
    D2D1_COLOR_F segBg{};           // Pure white segmented container
    D2D1_COLOR_F segActiveBg{};     // Bright-blue active segment fill
    D2D1_COLOR_F resetActive{};     // Bright-blue active reset icon
    D2D1_COLOR_F resetMuted{};      // Very faint blue-gray disabled reset icon
    D2D1_COLOR_F dangerHoverBg{};   // Soft coral hover wash for Exit
    D2D1_COLOR_F dangerText{};      // Clean red text for Exit hover
    D2D1_COLOR_F scrollbarThumb{};  // Restrained translucent bright-blue scrollbar
    COLORREF dwmCaptionColor = RGB(255, 255, 255);
    COLORREF dwmBorderColor = RGB(78, 174, 255);
};

inline D2D1_COLOR_F Rgba(std::uint8_t r, std::uint8_t g, std::uint8_t b, float a = 1.0f) noexcept {
    return D2D1::ColorF(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        a
    );
}

inline UiThemePalette GetThemePalette(bool /*lightTheme*/) noexcept {
    UiThemePalette p{};
    p.windowBg        = Rgba(249, 252, 255);
    p.headerBg        = Rgba(255, 255, 255);
    p.cardBg          = Rgba(255, 255, 255);
    p.cardHeaderHover = Rgba(30, 152, 255, 0.055f);
    p.border          = Rgba(42, 158, 255, 0.34f);
    p.divider         = Rgba(42, 158, 255, 0.18f);
    p.itemHover       = Rgba(30, 152, 255, 0.085f);
    p.itemPressed     = Rgba(30, 152, 255, 0.145f);
    p.textPrimary     = Rgba(20, 30, 44);
    p.textSecondary   = Rgba(92, 108, 128);
    p.textMuted       = Rgba(136, 152, 172);
    p.accent          = Rgba(24, 144, 255);
    p.accentHover     = Rgba(12, 126, 238);
    p.accentSoftBg    = Rgba(24, 144, 255, 0.10f);
    p.accentText      = Rgba(255, 255, 255);
    p.trackBg         = Rgba(24, 144, 255, 0.16f);
    p.switchOffBg     = Rgba(240, 247, 255);
    p.switchThumb     = Rgba(255, 255, 255);
    p.segBg           = Rgba(248, 251, 255);
    p.segActiveBg     = Rgba(24, 144, 255);
    p.resetActive     = Rgba(24, 144, 255);
    p.resetMuted      = Rgba(24, 144, 255, 0.20f);
    p.dangerHoverBg   = Rgba(229, 72, 77, 0.10f);
    p.dangerText      = Rgba(214, 52, 58);
    p.scrollbarThumb  = Rgba(24, 144, 255, 0.28f);
    p.dwmCaptionColor = RGB(255, 255, 255);
    p.dwmBorderColor  = RGB(88, 178, 255);
    return p;
}

inline void ApplyWin11WindowChrome(HWND hwnd, bool lightTheme, bool isPopup) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    const UiThemePalette pal = GetThemePalette(lightTheme);
    const BOOL darkMode = FALSE; // Pure-white theme always uses light titlebar & dark caption glyphs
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

// Minimalist Tintide flowing wave brand mark (3 fine curved lines in bright blue).
inline void DrawBrandWaveMark(
    ID2D1RenderTarget* rt,
    ID2D1Factory* factory,
    ID2D1SolidColorBrush* brush,
    float left,
    float top,
    float size
) {
    if (rt == nullptr || factory == nullptr || brush == nullptr) {
        return;
    }

    const D2D1_RECT_F badge = D2D1::RectF(left, top, left + size, top + size);
    brush->SetColor(Rgba(24, 144, 255, 0.09f));
    rt->FillRoundedRectangle(D2D1::RoundedRect(badge, 8.0f, 8.0f), brush);
    brush->SetColor(Rgba(24, 144, 255, 0.42f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(badge, 8.0f, 8.0f), brush, 1.0f);

    auto drawWave = [&](float yFrac, float amp, float alpha, float strokeW) {
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
        if (FAILED(factory->CreatePathGeometry(geo.GetAddressOf())) || !geo) {
            return;
        }
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(sink.GetAddressOf())) || !sink) {
            return;
        }
        const float x0 = left + size * 0.18f;
        const float x3 = left + size * 0.82f;
        const float yMid = top + size * yFrac;
        sink->BeginFigure(D2D1::Point2F(x0, yMid), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddBezier(D2D1::BezierSegment(
            D2D1::Point2F(left + size * 0.38f, yMid - amp),
            D2D1::Point2F(left + size * 0.62f, yMid + amp),
            D2D1::Point2F(x3, yMid)
        ));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();

        brush->SetColor(Rgba(24, 144, 255, alpha));
        rt->DrawGeometry(geo.Get(), brush, strokeW);
    };

    drawWave(0.36f, size * 0.14f, 0.45f, 1.5f);
    drawWave(0.52f, size * 0.16f, 0.85f, 1.8f);
    drawWave(0.68f, size * 0.13f, 0.60f, 1.5f);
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
    const float l = cx - halfSize;
    const float t = cy - halfSize * 0.9f;
    const float b = cy + halfSize * 0.9f;
    const float m = cx - halfSize * 0.1f;
    rt->DrawLine(D2D1::Point2F(m, t), D2D1::Point2F(l, t), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(l, t), D2D1::Point2F(l, b), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(l, b), D2D1::Point2F(m, b), brush, 1.4f);

    const float r = cx + halfSize;
    rt->DrawLine(D2D1::Point2F(cx - halfSize * 0.25f, cy), D2D1::Point2F(r, cy), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(r - halfSize * 0.55f, cy - halfSize * 0.50f), D2D1::Point2F(r, cy), brush, 1.4f);
    rt->DrawLine(D2D1::Point2F(r - halfSize * 0.55f, cy + halfSize * 0.50f), D2D1::Point2F(r, cy), brush, 1.4f);
}

} // namespace tintide::ui
