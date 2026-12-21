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

// Modern Flat Light palette (Notion / Linear inspired):
// 90% clean neutral whites & grays, restrained pure blue accent strictly for active focus states.
struct UiThemePalette {
    D2D1_COLOR_F contentBg{};       // Pure white content canvas (#FFFFFF)
    D2D1_COLOR_F sidebarBg{};       // Soft neutral gray sidebar (#F7F8FA)
    D2D1_COLOR_F divider{};         // Crisp 1px structural hairline (#E5E7EB)
    D2D1_COLOR_F rowDivider{};      // Whisper-light intra-group row separator (#F1F3F5)
    D2D1_COLOR_F borderSubtle{};    // Neutral outline for secondary buttons & active segments (#D8DDE4)
    D2D1_COLOR_F borderStrong{};    // Hover outline for secondary buttons (#C4CBD4)
    D2D1_COLOR_F navHover{};        // Subtle neutral hover wash (#111827 @ 4.5%)
    D2D1_COLOR_F navSelected{};     // Soft neutral selected pill (#111827 @ 7.5%)
    D2D1_COLOR_F itemHover{};       // Gentle neutral hover for menu items & buttons (#F3F4F6)
    D2D1_COLOR_F itemPressed{};     // Press wash for menu items & buttons (#E8EBEF)
    D2D1_COLOR_F segmentTrackBg{};  // Recessed neutral track for segmented controls (#F1F3F5)
    D2D1_COLOR_F segmentActiveBg{}; // Elevated crisp white active segment (#FFFFFF)
    D2D1_COLOR_F toggleOffBg{};     // Neutral solid pill track when OFF (#D1D5DB)
    D2D1_COLOR_F toggleDisabledBg{};// Faint neutral track for placeholder/disabled toggle (#E5E7EB)
    D2D1_COLOR_F badgeBg{};         // Soft neutral tag background (#F3F4F6)
    D2D1_COLOR_F textPrimary{};     // Deep neutral ink (#18181B)
    D2D1_COLOR_F textSecondary{};   // Balanced neutral slate (#6B7280)
    D2D1_COLOR_F textMuted{};       // Muted neutral gray for placeholders & disabled labels (#9CA3AF)
    D2D1_COLOR_F accent{};          // Restrained modern cobalt blue (#2563EB)
    D2D1_COLOR_F accentHover{};     // Deeper hover cobalt blue (#1D4ED8)
    D2D1_COLOR_F trackBg{};         // Clean neutral empty slider track (#E5E7EB)
    D2D1_COLOR_F resetActive{};     // Neutral-blue reset glyph (#6B7280 -> #2563EB on hover)
    D2D1_COLOR_F dangerHoverBg{};   // Soft red hover wash for Exit (#DC2626 @ 8%)
    D2D1_COLOR_F dangerText{};      // Clean red text & icon for Exit hover (#DC2626)
    D2D1_COLOR_F scrollbarThumb{};  // Subtle neutral scrollbar thumb (#9CA3AF @ 42%)
    COLORREF dwmCaptionColor = RGB(255, 255, 255);
    COLORREF dwmBorderColor = RGB(218, 222, 228);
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
    p.contentBg        = Rgba(255, 255, 255);
    p.sidebarBg        = Rgba(247, 248, 250);
    p.divider          = Rgba(229, 231, 235);
    p.rowDivider       = Rgba(241, 243, 245);
    p.borderSubtle     = Rgba(216, 221, 228);
    p.borderStrong     = Rgba(196, 203, 212);
    p.navHover         = Rgba(17, 24, 39, 0.045f);
    p.navSelected      = Rgba(17, 24, 39, 0.075f);
    p.itemHover        = Rgba(243, 244, 246);
    p.itemPressed      = Rgba(232, 235, 239);
    p.segmentTrackBg   = Rgba(241, 243, 245);
    p.segmentActiveBg  = Rgba(255, 255, 255);
    p.toggleOffBg      = Rgba(209, 213, 219);
    p.toggleDisabledBg = Rgba(229, 231, 235);
    p.badgeBg          = Rgba(243, 244, 246);
    p.textPrimary      = Rgba(24, 24, 27);
    p.textSecondary    = Rgba(107, 114, 128);
    p.textMuted        = Rgba(156, 163, 175);
    p.accent           = Rgba(37, 99, 235);
    p.accentHover      = Rgba(29, 78, 216);
    p.trackBg          = Rgba(229, 231, 235);
    p.resetActive      = Rgba(107, 114, 128);
    p.dangerHoverBg    = Rgba(220, 38, 38, 0.08f);
    p.dangerText       = Rgba(220, 38, 38);
    p.scrollbarThumb   = Rgba(156, 163, 175, 0.45f);
    p.dwmCaptionColor  = RGB(255, 255, 255);
    p.dwmBorderColor   = RGB(218, 222, 228);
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

// Minimalist flat Tintide wave badge (soft neutral-blue tint + subtle border + 3 smooth blue waves).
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

    const float radius = size * 0.24f;
    const D2D1_RECT_F badge = D2D1::RectF(left, top, left + size, top + size);
    brush->SetColor(Rgba(239, 246, 255));
    rt->FillRoundedRectangle(D2D1::RoundedRect(badge, radius, radius), brush);
    brush->SetColor(Rgba(219, 234, 254));
    rt->DrawRoundedRectangle(D2D1::RoundedRect(badge, radius, radius), brush, 1.0f);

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

        brush->SetColor(Rgba(37, 99, 235, alpha));
        rt->DrawGeometry(geo.Get(), brush, strokeW);
    };

    const float scale = size / 32.0f;
    drawWave(0.36f, size * 0.12f, 0.45f, std::max(1.1f, 1.35f * scale));
    drawWave(0.52f, size * 0.14f, 0.95f, std::max(1.25f, 1.6f * scale));
    drawWave(0.68f, size * 0.11f, 0.62f, std::max(1.1f, 1.35f * scale));
}

// Appearance nav icon: clean droplet/swatch geometry.
inline void DrawAppearanceIcon(
    ID2D1RenderTarget* rt,
    ID2D1Factory* factory,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize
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
    const float r = halfSize * 0.72f;
    const float topY = cy - halfSize * 0.98f;
    const float joinY = cy + halfSize * 0.18f;
    sink->BeginFigure(D2D1::Point2F(cx, topY), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddBezier(D2D1::BezierSegment(
        D2D1::Point2F(cx + r * 0.55f, cy - halfSize * 0.35f),
        D2D1::Point2F(cx + r, joinY - r * 0.45f),
        D2D1::Point2F(cx + r, joinY)
    ));
    sink->AddArc(D2D1::ArcSegment(
        D2D1::Point2F(cx - r, joinY),
        D2D1::SizeF(r, r),
        0.0f,
        D2D1_SWEEP_DIRECTION_CLOCKWISE,
        D2D1_ARC_SIZE_SMALL
    ));
    sink->AddBezier(D2D1::BezierSegment(
        D2D1::Point2F(cx - r, joinY - r * 0.45f),
        D2D1::Point2F(cx - r * 0.55f, cy - halfSize * 0.35f),
        D2D1::Point2F(cx, topY)
    ));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->DrawGeometry(geo.Get(), brush, 1.35f);
}

// Interaction nav icon: two gentle flowing wave lines.
inline void DrawInteractIcon(
    ID2D1RenderTarget* rt,
    ID2D1Factory* factory,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize
) {
    if (rt == nullptr || factory == nullptr || brush == nullptr) {
        return;
    }
    auto drawLineWave = [&](float yOffset) {
        Microsoft::WRL::ComPtr<ID2D1PathGeometry> geo;
        if (FAILED(factory->CreatePathGeometry(geo.GetAddressOf())) || !geo) {
            return;
        }
        Microsoft::WRL::ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(sink.GetAddressOf())) || !sink) {
            return;
        }
        const float y = cy + yOffset;
        const float amp = halfSize * 0.48f;
        sink->BeginFigure(D2D1::Point2F(cx - halfSize, y), D2D1_FIGURE_BEGIN_HOLLOW);
        sink->AddBezier(D2D1::BezierSegment(
            D2D1::Point2F(cx - halfSize * 0.35f, y - amp),
            D2D1::Point2F(cx + halfSize * 0.35f, y + amp),
            D2D1::Point2F(cx + halfSize, y)
        ));
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        rt->DrawGeometry(geo.Get(), brush, 1.35f);
    };
    drawLineWave(-halfSize * 0.38f);
    drawLineWave(halfSize * 0.38f);
}

// Interaction / Response nav icon: clean ripple pulse (center dot + concentric arcs).
inline void DrawResponseIcon(
    ID2D1RenderTarget* rt,
    ID2D1Factory* factory,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize
) {
    if (rt == nullptr || factory == nullptr || brush == nullptr) {
        return;
    }
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 1.8f, 1.8f), brush);
    rt->DrawEllipse(
        D2D1::Ellipse(D2D1::Point2F(cx, cy), halfSize * 0.56f, halfSize * 0.56f),
        brush,
        1.2f
    );
    rt->DrawEllipse(
        D2D1::Ellipse(D2D1::Point2F(cx, cy), halfSize * 0.96f, halfSize * 0.96f),
        brush,
        1.1f
    );
}

// Crisp chevron icon for collapsible section headers (right when collapsed, down when expanded).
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
        rt->DrawLine(
            D2D1::Point2F(cx - halfSize, cy - halfSize * 0.45f),
            D2D1::Point2F(cx, cy + halfSize * 0.55f),
            brush,
            1.45f
        );
        rt->DrawLine(
            D2D1::Point2F(cx, cy + halfSize * 0.55f),
            D2D1::Point2F(cx + halfSize, cy - halfSize * 0.45f),
            brush,
            1.45f
        );
    } else {
        rt->DrawLine(
            D2D1::Point2F(cx - halfSize * 0.45f, cy - halfSize),
            D2D1::Point2F(cx + halfSize * 0.55f, cy),
            brush,
            1.45f
        );
        rt->DrawLine(
            D2D1::Point2F(cx + halfSize * 0.55f, cy),
            D2D1::Point2F(cx - halfSize * 0.45f, cy + halfSize),
            brush,
            1.45f
        );
    }
}

// Advanced / Settings sliders icon.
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
    const float yTop = cy - halfSize * 0.48f;
    const float yBot = cy + halfSize * 0.48f;
    rt->DrawLine(D2D1::Point2F(cx - halfSize, yTop), D2D1::Point2F(cx + halfSize, yTop), brush, 1.3f);
    rt->DrawLine(D2D1::Point2F(cx - halfSize, yBot), D2D1::Point2F(cx + halfSize, yBot), brush, 1.3f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - halfSize * 0.32f, yTop), 1.9f, 1.9f), brush);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + halfSize * 0.34f, yBot), 1.9f, 1.9f), brush);
}

// System nav icon: clean rounded window/console frame.
inline void DrawSystemIcon(
    ID2D1RenderTarget* rt,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize
) {
    if (rt == nullptr || brush == nullptr) {
        return;
    }
    const D2D1_RECT_F box = D2D1::RectF(
        cx - halfSize * 0.95f,
        cy - halfSize * 0.82f,
        cx + halfSize * 0.95f,
        cy + halfSize * 0.82f
    );
    rt->DrawRoundedRectangle(D2D1::RoundedRect(box, 2.0f, 2.0f), brush, 1.3f);
    const float barY = box.top + halfSize * 0.55f;
    rt->DrawLine(D2D1::Point2F(box.left, barY), D2D1::Point2F(box.right, barY), brush, 1.15f);
    rt->DrawLine(
        D2D1::Point2F(cx - halfSize * 0.48f, cy + halfSize * 0.25f),
        D2D1::Point2F(cx + halfSize * 0.18f, cy + halfSize * 0.25f),
        brush,
        1.25f
    );
}

// About nav icon: crisp circle with "i".
inline void DrawAboutIcon(
    ID2D1RenderTarget* rt,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize
) {
    if (rt == nullptr || brush == nullptr) {
        return;
    }
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), halfSize * 0.92f, halfSize * 0.92f), brush, 1.3f);
    rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - halfSize * 0.34f), 0.95f, 0.95f), brush);
    rt->DrawLine(
        D2D1::Point2F(cx, cy - halfSize * 0.04f),
        D2D1::Point2F(cx, cy + halfSize * 0.48f),
        brush,
        1.35f
    );
}

// External link arrow icon (top-right arrow out of box).
inline void DrawExternalLinkIcon(
    ID2D1RenderTarget* rt,
    ID2D1Brush* brush,
    float cx,
    float cy,
    float halfSize
) {
    if (rt == nullptr || brush == nullptr) {
        return;
    }
    const float l = cx - halfSize * 0.82f;
    const float r = cx + halfSize * 0.82f;
    const float t = cy - halfSize * 0.82f;
    const float b = cy + halfSize * 0.82f;
    rt->DrawLine(D2D1::Point2F(cx - halfSize * 0.12f, t), D2D1::Point2F(l, t), brush, 1.2f);
    rt->DrawLine(D2D1::Point2F(l, t), D2D1::Point2F(l, b), brush, 1.2f);
    rt->DrawLine(D2D1::Point2F(l, b), D2D1::Point2F(r, b), brush, 1.2f);
    rt->DrawLine(D2D1::Point2F(r, b), D2D1::Point2F(r, cy + halfSize * 0.12f), brush, 1.2f);
    rt->DrawLine(D2D1::Point2F(cx - halfSize * 0.10f, cy + halfSize * 0.10f), D2D1::Point2F(r, t), brush, 1.25f);
    rt->DrawLine(D2D1::Point2F(cx + halfSize * 0.25f, t), D2D1::Point2F(r, t), brush, 1.25f);
    rt->DrawLine(D2D1::Point2F(r, t), D2D1::Point2F(r, cy - halfSize * 0.25f), brush, 1.25f);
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

    rt->DrawGeometry(geo.Get(), brush, 1.35f);

    const float arrowLen = radius * 0.58f;
    const D2D1_POINT_2F tip = D2D1::Point2F(startPt.x - 0.5f, startPt.y + 0.5f);
    rt->DrawLine(tip, D2D1::Point2F(tip.x + arrowLen, tip.y - 0.3f), brush, 1.35f);
    rt->DrawLine(tip, D2D1::Point2F(tip.x + 0.2f, tip.y - arrowLen), brush, 1.35f);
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
        const float barW = halfSize * 0.38f;
        const float gap = halfSize * 0.30f;
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx - gap - barW, cy - halfSize, cx - gap, cy + halfSize), 0.9f, 0.9f),
            brush
        );
        rt->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(cx + gap, cy - halfSize, cx + gap + barW, cy + halfSize), 0.9f, 0.9f),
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
    sink->BeginFigure(D2D1::Point2F(cx - halfSize * 0.58f, cy - halfSize), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(cx + halfSize * 0.85f, cy));
    sink->AddLine(D2D1::Point2F(cx - halfSize * 0.58f, cy + halfSize));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    rt->FillGeometry(geo.Get(), brush);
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
    rt->DrawLine(D2D1::Point2F(m, t), D2D1::Point2F(l, t), brush, 1.3f);
    rt->DrawLine(D2D1::Point2F(l, t), D2D1::Point2F(l, b), brush, 1.3f);
    rt->DrawLine(D2D1::Point2F(l, b), D2D1::Point2F(m, b), brush, 1.3f);

    const float r = cx + halfSize;
    rt->DrawLine(D2D1::Point2F(cx - halfSize * 0.22f, cy), D2D1::Point2F(r, cy), brush, 1.3f);
    rt->DrawLine(D2D1::Point2F(r - halfSize * 0.52f, cy - halfSize * 0.48f), D2D1::Point2F(r, cy), brush, 1.3f);
    rt->DrawLine(D2D1::Point2F(r - halfSize * 0.52f, cy + halfSize * 0.48f), D2D1::Point2F(r, cy), brush, 1.3f);
}

} // namespace tintide::ui
