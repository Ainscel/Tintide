#pragma once

#include "app/updater.hpp"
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
    std::function<void()> onOpenProjectUrl;
    std::function<void()> onCheckUpdate;
    std::function<void()> onDownloadAndInstallUpdate;
    std::function<void()> onInstallReadyUpdate;
};

// Lightweight on-demand Direct2D/DirectWrite Settings Window (modern flat light style,
// left navigation sidebar + right content pane). Destroyed completely on close for 0 idle RAM.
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
        const UpdateStatus& initialUpdateStatus,
        SettingsUiCallbacks callbacks
    );
    void Close();
    void SetLightTheme(bool lightTheme);
    void SyncExternalConfig(const AppConfig& config);
    void SyncUpdateStatus(const UpdateStatus& status);
    void SelectAboutTab();

    [[nodiscard]] bool IsOpen() const noexcept { return hwnd_ != nullptr; }

private:
    enum class NavTab : int {
        Color = 0,
        Flow = 1,
        Interaction = 2,
        System = 3,
        About = 4
    };

    enum class CollapsibleGroup : int {
        None = 0,
        ColorFineTune = 1,
        FlowFineTune = 2,
        WindowFineTune = 3
    };

    enum class ControlKind {
        SliderFloat,
        SliderInt,
        RangeSliderInt,
        Toggle,
        Segmented,
        ActionButton,
        CollapsibleHeader
    };

    enum class SettingId {
        None,
        // 色彩外观
        ColorMode,
        WallpaperColorPreset,
        ColorPreset,
        WindowColorPercent,
        ColorDebounceLevel,
        TrayReadabilityMode,
        WallpaperSampleAboveTaskbar,
        WindowSampleMode,
        WindowBorderStartPx,
        WindowPigmentStartTide,
        // 流动效果
        FlowSpeed,
        StreamSharpness,
        Laziness,
        EnableShoreline,
        ShorelineHeightRange,
        SlopeFlowFollow,
        // 交互响应
        EnableSnapTide,
        EnableWindowDipTide,
        WindowDipTriggerMode,
        EnableBowWave,
        TideSlopeWidth,
        SubmergedFullDepth,
        // 系统设置
        AutoStart,
        EnableRendering,
        PerformanceMode,
        OpenConfig,
        OpenLogs,
        EnableVerboseLogs,
        ResetAll,
        // 关于
        OpenProjectUrl,
        CheckUpdate,
        AutoCheckUpdate,
        UpdateNotifyMode
    };

    struct RowLayout {
        NavTab tab = NavTab::Color;
        SettingId id = SettingId::FlowSpeed;
        ControlKind kind = ControlKind::SliderFloat;
        CollapsibleGroup collapsibleGroup = CollapsibleGroup::None; // Non-None for CollapsibleHeader rows
        CollapsibleGroup parentGroup = CollapsibleGroup::None;      // Non-None for rows nested inside a collapsible group
        std::wstring groupTitle;   // Non-empty starts a new visual section group
        std::wstring title;
        std::wstring subtitle;
        std::wstring actionLabel;  // For ActionButton rows
        std::wstring badgeLabel;   // Optional muted pill (e.g. "敬请期待")
        std::vector<std::wstring> options;
        float minVal = 0.0f;
        float maxVal = 1.0f;
        float stepVal = 0.01f;
        bool isPlaceholder = false;
        bool isExternalLink = false;
        bool hasReset = true;

        // Computed content-space DIP rects (before scrollY subtraction)
        D2D1_RECT_F groupHeaderRect{};
        D2D1_RECT_F rowRect{};
        D2D1_RECT_F controlRect{};
        D2D1_RECT_F valueRect{};
        D2D1_RECT_F badgeRect{};
        D2D1_RECT_F resetBtnRect{};
        bool showTopDivider = false;
    };

    enum class HitZone {
        None,
        NavItem,
        RowControl,
        RowReset,
        ScrollbarThumb
    };

    struct HitResult {
        HitZone zone = HitZone::None;
        int index = -1;        // NavTab index or visible row index (into rows_)
        int segmentIndex = -1; // Segmented option index
    };

    static bool EnsureClassRegistered(HINSTANCE hInst);
    static LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool EnsureGraphicsResources();
    void DiscardGraphicsResources();
    void BuildRowDescriptors();
    void RecomputeLayout();
    void Render();

    [[nodiscard]] bool IsRowVisible(const RowLayout& row) const noexcept;
    [[nodiscard]] bool IsGroupModified(CollapsibleGroup group) const noexcept;
    [[nodiscard]] bool IsRowModified(SettingId id) const noexcept;
    [[nodiscard]] bool AnySettingModified() const noexcept;
    [[nodiscard]] float GetRowNumericValue(SettingId id) const noexcept;
    void GetRowRangeValues(SettingId id, int& outMin, int& outMax) const noexcept;
    [[nodiscard]] int ChooseRangeThumb(const RowLayout& row, float dipX) const noexcept;
    [[nodiscard]] int GetRowSegmentIndex(SettingId id) const noexcept;
    [[nodiscard]] bool GetRowToggleValue(SettingId id) const noexcept;
    [[nodiscard]] std::wstring FormatRowValue(SettingId id) const;

    bool ApplySliderFromDipX(int rowIndex, float dipX);
    void ApplySegmentClick(int rowIndex, int segmentIndex);
    void ApplyToggleClick(int rowIndex);
    void TriggerActionClick(SettingId id);
    void ResetSingleSetting(SettingId id);
    void ResetAllSettings();

    void NotifyPreviewAndScheduleSave(bool commitImmediately);
    void FlushPendingSave();

    HitResult HitTest(float dipX, float dipY) const noexcept;
    void ClampScroll() noexcept;

    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    float clientWidthDip_ = 820.0f;
    float clientHeightDip_ = 540.0f;
    bool lightTheme_ = true;
    NavTab activeTab_ = NavTab::Color;
    bool groupExpanded_[4]{false, false, false, false};

    AppConfig config_{};
    UpdateStatus updateStatus_{};
    bool autoStartEnabled_ = false;
    bool dirtySave_ = false;

    float scrollY_ = 0.0f;
    float contentHeightDip_ = 0.0f;
    float maxScrollY_ = 0.0f;

    std::vector<RowLayout> rows_;
    D2D1_RECT_F navItemRects_[5]{};
    D2D1_RECT_F aboutHeroRect_{};
    D2D1_RECT_F scrollbarTrackRect_{};
    D2D1_RECT_F scrollbarThumbRect_{};

    HitResult hovered_{};
    int hoveredRowIndex_ = -1; // Tracks which row cursor is inside (for subtle reset reveal)
    int draggingSliderRow_ = -1;
    int draggingRangeThumb_ = -1; // 0 = lower bound thumb, 1 = upper bound thumb
    bool draggingScrollbar_ = false;
    float scrollbarDragStartY_ = 0.0f;
    float scrollbarDragStartScroll_ = 0.0f;
    bool mouseTracked_ = false;

    SettingsUiCallbacks callbacks_{};

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> brandLogoBitmap_;
    bool brandLogoLoadAttempted_ = false;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> aboutBannerBitmap_;
    bool aboutBannerLoadAttempted_ = false;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> brandTitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> pageTitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> navFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> navActiveFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> groupFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> labelFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> subFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> valueFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> centerSmallFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> centerMediumFormat_;
};

} // namespace tintide
