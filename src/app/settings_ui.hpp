#pragma once

#include "core/config.hpp"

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
#include <string>
#include <vector>

namespace tintide {

struct SettingsUiCallbacks {
    std::function<void(const AppConfig&)> onLivePreview;
    std::function<void(const AppConfig&)> onCommitSave;
    std::function<bool()> onQueryAutoStart;
    std::function<bool(bool)> onSetAutoStart;
    std::function<void()> onOpenConfigFile;
    std::function<void()> onOpenLogDir;
};

// Lightweight on-demand Direct2D/DirectWrite Settings Window aligned with Win11 Fluent style.
// Destroyed completely on close to keep Tintide's resident memory minimal.
class SettingsWindow {
public:
    SettingsWindow() = default;
    ~SettingsWindow() { Close(); }

    SettingsWindow(const SettingsWindow&) = delete;
    SettingsWindow& operator=(const SettingsWindow&) = delete;

    void ShowOrFocus(
        HWND ownerHwnd,
        const AppConfig& initialConfig,
        bool lightTheme,
        SettingsUiCallbacks callbacks
    );
    void Close();
    void SetLightTheme(bool lightTheme);
    void SyncExternalConfig(const AppConfig& config);

    [[nodiscard]] bool IsOpen() const noexcept { return hwnd_ != nullptr; }

private:
    enum class ControlKind {
        SliderFloat,
        SliderInt,
        Toggle,
        Segmented
    };

    enum class SettingId {
        ColorMode,
        ColorPreset,
        FlowSpeed,
        Laziness,
        WindowColorPercent,
        TideSlopeWidth,
        StreamSharpness,
        ColorDebounceLevel,
        EnableShoreline,
        EnableBowWave,
        EnableTrayClamp,
        AutoStart,
        WallpaperSampleAboveTaskbar,
        WindowSampleMode,
        WindowBorderStartPx,
        SubmergedFullDepth,
        WindowPigmentStartTide,
        SlopeFlowFollow
    };

    struct RowLayout {
        SettingId id = SettingId::FlowSpeed;
        ControlKind kind = ControlKind::SliderFloat;
        bool isAdvanced = false;
        std::wstring title;
        std::wstring subtitle;
        std::vector<std::wstring> options;
        float minVal = 0.0f;
        float maxVal = 1.0f;
        float stepVal = 0.01f;

        // Computed content-space DIP rects (before scrollY subtraction)
        D2D1_RECT_F rowRect{};
        D2D1_RECT_F controlRect{};
        D2D1_RECT_F resetBtnRect{};
    };

    enum class HitZone {
        None,
        RowControl,
        RowReset,
        AdvancedHeader,
        FooterOpenConfig,
        FooterOpenLogs,
        FooterResetAll,
        ScrollbarThumb
    };

    struct HitResult {
        HitZone zone = HitZone::None;
        int rowIndex = -1;
        int segmentIndex = -1;
    };

    static bool EnsureClassRegistered(HINSTANCE hInst);
    static LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool EnsureGraphicsResources();
    void DiscardGraphicsResources();
    void BuildRowDescriptors();
    void RecomputeLayout();
    void Render();

    [[nodiscard]] bool IsRowModified(SettingId id) const noexcept;
    [[nodiscard]] bool AnySettingModified() const noexcept;
    [[nodiscard]] float GetRowNumericValue(SettingId id) const noexcept;
    [[nodiscard]] int GetRowSegmentIndex(SettingId id) const noexcept;
    [[nodiscard]] bool GetRowToggleValue(SettingId id) const noexcept;
    [[nodiscard]] std::wstring FormatRowValue(SettingId id) const;

    bool ApplySliderFromDipX(int rowIndex, float dipX);
    void ApplySegmentClick(int rowIndex, int segmentIndex);
    void ApplyToggleClick(int rowIndex);
    void ResetSingleSetting(SettingId id);
    void ResetAllSettings();

    void NotifyPreviewAndScheduleSave(bool commitImmediately);
    void FlushPendingSave();

    HitResult HitTest(float dipX, float dipY) const noexcept;
    void ClampScroll() noexcept;

    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    float clientWidthDip_ = 540.0f;
    float clientHeightDip_ = 680.0f;
    bool lightTheme_ = false;
    bool advancedExpanded_ = false;

    AppConfig config_{};
    bool autoStartEnabled_ = false;
    bool dirtySave_ = false;

    float scrollY_ = 0.0f;
    float contentHeightDip_ = 0.0f;
    float maxScrollY_ = 0.0f;

    std::vector<RowLayout> rows_;
    D2D1_RECT_F card1Rect_{};
    D2D1_RECT_F card2Rect_{};
    D2D1_RECT_F card3Rect_{};
    D2D1_RECT_F advancedHeaderRect_{};
    D2D1_RECT_F footerOpenConfigRect_{};
    D2D1_RECT_F footerOpenLogsRect_{};
    D2D1_RECT_F footerResetAllRect_{};
    D2D1_RECT_F scrollbarTrackRect_{};
    D2D1_RECT_F scrollbarThumbRect_{};

    HitResult hovered_{};
    int draggingSliderRow_ = -1;
    bool draggingScrollbar_ = false;
    float scrollbarDragStartY_ = 0.0f;
    float scrollbarDragStartScroll_ = 0.0f;
    bool mouseTracked_ = false;

    SettingsUiCallbacks callbacks_{};

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> titleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> sectionFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> labelFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> subFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> valueFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> centerSmallFormat_;
};

} // namespace tintide
