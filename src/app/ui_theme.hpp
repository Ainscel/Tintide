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

// Modern Flat Pure-White + Restrained Pure-Blue palette shared by SettingsWindow & TrayPopupMenu.
struct UiThemePalette {
    D2D1_COLOR_F windowBg{};        // Pure white canvas (#FFFFFF)
    D2D1_COLOR_F cardBg{};          // Pure white surface (#FFFFFF)
    D2D1_COLOR_F borderBlue{};      // Crisp pure cobalt-blue fine outline
    D2D1_COLOR_F borderSubtle{};    // Ultra-subtle neutral outline for inactive controls
    D2D1_COLOR_F itemHover{};       // Whisper-light neutral-blue hover wash
    D2D1_COLOR_F itemPressed{};     // Subtle press wash
    D2D1_COLOR_F textPrimary{};     // Deep ink (#161E29) — used for titles, values, active labels
    D2D1_COLOR_F textSecondary{};   // Neutral slate (#667282)
    D2D1_COLOR_F textMuted{};       // Muted light slate (#9AA4B2)
    D2D1_COLOR_F accent{};          // Pure crisp cobalt blue (#1A66FF)
    D2D1_COLOR_F accentHover{};     // Deeper pure blue (#0E54E5)
    D2D1_COLOR_F trackBg{};         // Subtle neutral-cool slider empty track
    D2D1_COLOR_F resetActive{};     // Pure blue active reset icon
    D2D1_COLOR_F resetMuted{};      // Faint neutral disabled reset icon
    D2D1_COLOR_F dangerHoverBg{};   // Soft coral hover wash for Exit
    D2D1_COLOR_F dangerText{};      // Clean red text for Exit hover
    D2D1_COLOR_F scrollbarThumb{};  // Restrained translucent scrollbar
    COLORREF dwmCaptionColor = RGB(255, 255, 255);
    COLORREF dwmBorderColor = RGB(74, 134, 255);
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
    p.windowBg       = Rgba(255, 255, 255);
    p.cardBg         = Rgba(255, 255, 255);
    p.borderBlue     = Rgba(26, 102, 255, 0.72f);
    p.borderSubtle   = Rgba(214, 222, 232, 1.0f);
    p.itemHover      = Rgba(26, 102, 255, 0.055f);
    p.itemPressed    = Rgba(26, 102, 255, 0.105f);
    p.textPrimary    = Rgba(22, 30, 41);
    p.textSecondary  = Rgba(104, 115, 130);
    p.textMuted      = Rgba(154, 164, 178);
    p.accent         = Rgba(26, 102, 255);
    p.accentHover    = Rgba(14, 84, 229);
    p.trackBg        = Rgba(226, 232, 240);
    p.resetActive    = Rgba(26, 102, 255);
    p.resetMuted     = Rgba(196, 204, 214);
    p.dangerHoverBg  = Rgba(226, 68, 72, 0.085f);
    p.dangerText     = Rgba(208, 48, 54);
    p.scrollbarThumb = Rgba(26, 102, 255, 0.24f);
    p.dwmCaptionColor = RGB(255, 255, 255);
    p.dwmBorderColor  = RGB(74, 134, 255);
    return p;
}

inline void ApplyWin11WindowChrome(HWND hwnd, bool lightTheme, bool isPopup) noexcept {
    if (hwnd == nullptr) {
        return;
    }
    const UiThemePalette pal = GetThemePalette(lightTheme);
    const BOOL darkMode = FALSE;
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

// Draws a flat horizontal blue divider that gently fades out at both left and right edges.
inline void DrawFadedBlueDivider(
    ID2D1RenderTarget* rt,
    float left,
    float right,
    float y,
    float peakAlpha = 0.34f,
    float strokeWidth = 1.0f
) {
    if (rt == nullptr || right <= left + 4.0f) {
        return;
    }

    D2D1_GRADIENT_STOP stops[4]{};
    stops[0].position = 0.00f;
    stops[0].color = Rgba(26, 102, 255, 0.0f);
    stops[1].position = 0.14f;
    stops[1].color = Rgba(26, 102, 255, peakAlpha);
    stops[2].position = 0.86f;
    stops[2].color = Rgba(26, 102, 255, peakAlpha);
    stops[3].position = 1.00f;
    stops[3].color = Rgba(26, 102, 255, 0.0f);

    Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> stopCollection;
    if (FAILED(rt->CreateGradientStopCollection(stops, 4, stopCollection.GetAddressOf())) || !stopCollection) {
        return;
    }

    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> gradBrush;
    if (FAILED(rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(left, y), D2D1::Point2F(right, y)),
            stopCollection.Get(),
            gradBrush.GetAddressOf())) ||
        !gradBrush) {
        return;
    }

    rt->DrawLine(D2D1::Point2F(left, y), D2D1::Point2F(right, y), gradBrush.Get(), strokeWidth);
}

// Flat minimalist Tintide wave mark (white interior + fine blue border + 3 pure-blue waves).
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
    brush->SetColor(Rgba(255, 255, 255));
    rt->FillRoundedRectangle(D2D1::RoundedRect(badge, 7.0f, 7.0f), brush);
    brush->SetColor(Rgba(26, 102, 255, 0.65f));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(badge, 7.0f, 7.0f), brush, 1.0f);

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

        brush->SetColor(Rgba(26, 102, 255, alpha));
        rt->DrawGeometry(geo.Get(), brush, strokeW);
    };

    drawWave(0.36f, size * 0.13f, 0.45f, 1.4f);
    drawWave(0.52f, size * 0.15f, 0.92f, 1.6f);
    drawWave(0.68f, size * 0.12f, 0.60f, 1.4f);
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

    rt->DrawGeometry(geo.Get(), brush, 1.4f);

    const float arrowLen = radius * 0.60f;
    const D2D1_POINT_2F tip = D2D1::Point2F(startPt.x - 0.5f, startPt.y + 0.5f);
    rt->DrawLine(tip, D2D1::Point2F(tip.x + arrowLen, tip.y - 0.3f), brush, 1.4f);
    rt->DrawLine(tip, D2D1::Point2F(tip.x + 0.2f, tip.y - arrowLen), brush, 1.4f);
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
        rt->DrawLine(D2D1::Point2F(cx - halfSize, cy - halfSize * 0.45f), D2D1::Point2F(cx, cy + halfSize * 0.55f), brush, 1.5f);
        rt->DrawLine(D2D1::Point2F(cx, cy + halfSize * 0.55f), D2D1::Point2F(cx + halfSize, cy - halfSize * 0.45f), brush, 1.5f);
    } else {
        rt->DrawLine(D2D1::Point2F(cx - halfSize * 0.45f, cy - halfSize), D2D1::Point2F(cx + halfSize * 0.55f, cy), brush, 1.5f);
        rt->DrawLine(D2D1::Point2F(cx + halfSize * 0.55f, cy), D2D1::Point2F(cx - halfSize * 0.45f, cy + halfSize), brush, 1.5f);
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
        const float barW = halfSize * 0.40f;
        const float gap = halfSize * 0.32f;
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx - gap - barW, cy - halfSize, cx - gap, cy + halfSize), 0.8f, 0.8f),
            brush
        );
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx + gap, cy - halfSize, cx + gap + barW, cy + halfSize), 0.8f, 0.8f),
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
    sink->BeginFigure(D2D1::Point2F(cx - halfSize * 0.62f, cy - halfSize), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(cx + halfSize * 0.88f, cy));
    sink->AddLine(D2D1::Point2F(cx - halfSize * 0.62f, cy + halfSize));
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
    rt->DrawLine(D2D1::Point2F(cx - halfSize, yTop), D2D1::Point2F(cx + halfSize, yTop), brush, 1.25f);
    rt->DrawLine(D2D1::Point2F(cx - halfSize, yBot), D2D1::Point2F(cx + halfSize, yBot), brush, 1.25f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - halfSize * 0.30f, yTop), 1.8f, 1.8f), brush);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + halfSize * 0.35f, yBot), 1.8f, 1.8f), brush);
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
    const float t = cy - halfSize * 0.88f;
    const float b = cy + halfSize * 0.88f;
    const float m = cx - halfSize * 0.10f;
    rt->DrawLine(D2D1::Point2F(m, t), D2D1::Point2F(l, t), brush, 1.25f);
    rt->DrawLine(D2D1::Point2F(l, t), D2D1::Point2F(l, b), brush, 1.25f);
    rt->DrawLine(D2D1::Point2F(l, b), D2D1::Point2F(m, b), brush, 1.25f);

    const float r = cx + halfSize;
    rt->DrawLine(D2D1::Point2F(cx - halfSize * 0.22f, cy), D2D1::Point2F(r, cy), brush, 1.25f);
    rt->DrawLine(D2D1::Point2F(r - halfSize * 0.52f, cy - halfSize * 0.48f), D2D1::Point2F(r, cy), brush, 1.25f);
    rt->DrawLine(D2D1::Point2F(r - halfSize * 0.52f, cy + halfSize * 0.48f), D2D1::Point2F(r, cy), brush, 1.25f);
}

} // namespace tintide::ui
