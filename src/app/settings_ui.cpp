#include "app/settings_ui.hpp"

#include "app/ui_theme.hpp"
#include "core/logger.hpp"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace tintide {

namespace {

constexpr wchar_t kSettingsWindowClass[] = L"TintideSettingsWindow";
constexpr UINT_PTR kTimerDebouncedSave = 101;
constexpr UINT kDebouncedSaveDelayMs = 250;

constexpr float kDefaultWidthDip = 640.0f;
constexpr float kDefaultHeightDip = 740.0f;
constexpr float kMinWidthDip = 560.0f;
constexpr float kMinHeightDip = 480.0f;

constexpr float kHeaderHeightDip = 74.0f;
constexpr float kFooterHeightDip = 58.0f;
constexpr float kOuterPadDip = 22.0f;
constexpr float kCardPadXDip = 20.0f;
constexpr float kCardGapDip = 16.0f;
constexpr float kCardHeaderHDip = 40.0f;
constexpr float kRowToggleHDip = 58.0f;
constexpr float kRowSliderSubHDip = 78.0f;
constexpr float kRowSliderCompactHDip = 64.0f;
constexpr float kResetBtnSizeDip = 26.0f;
constexpr float kResetGapDip = 10.0f;

int DipToPx(float dip, UINT dpi) noexcept {
    return static_cast<int>(std::lround(dip * static_cast<float>(dpi) / 96.0f));
}

bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

bool NearlyEqual(float a, float b, float eps = 0.004f) noexcept {
    return std::abs(a - b) <= eps;
}

} // namespace

bool SettingsWindow::EnsureClassRegistered(HINSTANCE hInst) {
    static bool registered = false;
    if (registered) {
        return true;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &SettingsWindow::SettingsWndProc;
    wc.hInstance = hInst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSettingsWindowClass;
    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        LogError("SettingsUI", "RegisterClassExW failed: " + Logger::FormatWin32Error(::GetLastError()));
        return false;
    }
    registered = true;
    return true;
}

void SettingsWindow::ShowOrFocus(
    HWND ownerHwnd,
    const AppConfig& initialConfig,
    bool lightTheme,
    SettingsUiCallbacks callbacks
) {
    callbacks_ = std::move(callbacks);
    config_ = initialConfig;
    lightTheme_ = lightTheme;
    if (callbacks_.onQueryAutoStart) {
        autoStartEnabled_ = callbacks_.onQueryAutoStart();
    }

    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ui::ApplyWin11WindowChrome(hwnd_, lightTheme_, false);
        if (::IsIconic(hwnd_)) {
            ::ShowWindow(hwnd_, SW_RESTORE);
        } else {
            ::ShowWindow(hwnd_, SW_SHOW);
        }
        ::SetForegroundWindow(hwnd_);
        ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    HINSTANCE hInst = ::GetModuleHandleW(nullptr);
    if (!EnsureClassRegistered(hInst)) {
        return;
    }

    POINT cursorPt{};
    ::GetCursorPos(&cursorPt);
    HMONITOR mon = ::MonitorFromPoint(cursorPt, MONITOR_DEFAULTTONEAREST);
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

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME;
    RECT desired{0, 0, DipToPx(kDefaultWidthDip, dpi_), DipToPx(kDefaultHeightDip, dpi_)};
    ::AdjustWindowRectExForDpi(&desired, style, FALSE, 0, dpi_);

    const int maxW = std::max(440, static_cast<int>(workArea.right - workArea.left) - 40);
    const int maxH = std::max(420, static_cast<int>(workArea.bottom - workArea.top) - 40);
    const int winW = std::min(static_cast<int>(desired.right - desired.left), maxW);
    const int winH = std::min(static_cast<int>(desired.bottom - desired.top), maxH);
    const int winX = workArea.left + ((workArea.right - workArea.left) - winW) / 2;
    const int winY = workArea.top + ((workArea.bottom - workArea.top) - winH) / 2;

    scrollY_ = 0.0f;
    hovered_ = {};
    draggingSliderRow_ = -1;
    draggingScrollbar_ = false;
    mouseTracked_ = false;
    dirtySave_ = false;

    BuildRowDescriptors();

    hwnd_ = ::CreateWindowExW(
        0,
        kSettingsWindowClass,
        L"Tintide 设置",
        style,
        winX,
        winY,
        winW,
        winH,
        nullptr,
        nullptr,
        hInst,
        this
    );
    if (hwnd_ == nullptr) {
        LogError("SettingsUI", "CreateWindowExW failed: " + Logger::FormatWin32Error(::GetLastError()));
        return;
    }

    ui::ApplyWin11WindowChrome(hwnd_, lightTheme_, false);

    RECT clientRc{};
    ::GetClientRect(hwnd_, &clientRc);
    clientWidthDip_ = static_cast<float>(std::max<LONG>(1, clientRc.right - clientRc.left)) * 96.0f / static_cast<float>(dpi_);
    clientHeightDip_ = static_cast<float>(std::max<LONG>(1, clientRc.bottom - clientRc.top)) * 96.0f / static_cast<float>(dpi_);
    RecomputeLayout();

    ::ShowWindow(hwnd_, SW_SHOWNORMAL);
    ::SetForegroundWindow(hwnd_);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
    LogInfo("SettingsUI", "Opened lightweight Direct2D settings window (white + bright-blue theme).");
}

void SettingsWindow::Close() {
    if (hwnd_ != nullptr) {
        FlushPendingSave();
        HWND target = hwnd_;
        hwnd_ = nullptr;
        ::DestroyWindow(target);
    }
    DiscardGraphicsResources();
}

void SettingsWindow::SetLightTheme(bool lightTheme) {
    lightTheme_ = lightTheme;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ui::ApplyWin11WindowChrome(hwnd_, lightTheme_, false);
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::SyncExternalConfig(const AppConfig& config) {
    if (draggingSliderRow_ >= 0) {
        return;
    }
    config_ = config;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::BuildRowDescriptors() {
    rows_.clear();
    rows_.reserve(18);

    auto addSeg = [&](SettingId id, bool adv, const wchar_t* title, const wchar_t* sub, std::vector<std::wstring> opts) {
        RowLayout r{};
        r.id = id;
        r.kind = ControlKind::Segmented;
        r.isAdvanced = adv;
        r.title = title;
        r.subtitle = sub;
        r.options = std::move(opts);
        rows_.push_back(std::move(r));
    };
    auto addFloat = [&](SettingId id, bool adv, const wchar_t* title, const wchar_t* sub, float mn, float mx, float st) {
        RowLayout r{};
        r.id = id;
        r.kind = ControlKind::SliderFloat;
        r.isAdvanced = adv;
        r.title = title;
        r.subtitle = sub;
        r.minVal = mn;
        r.maxVal = mx;
        r.stepVal = st;
        rows_.push_back(std::move(r));
    };
    auto addInt = [&](SettingId id, bool adv, const wchar_t* title, const wchar_t* sub, int mn, int mx) {
        RowLayout r{};
        r.id = id;
        r.kind = ControlKind::SliderInt;
        r.isAdvanced = adv;
        r.title = title;
        r.subtitle = sub;
        r.minVal = static_cast<float>(mn);
        r.maxVal = static_cast<float>(mx);
        r.stepVal = 1.0f;
        rows_.push_back(std::move(r));
    };
    auto addToggle = [&](SettingId id, bool adv, const wchar_t* title, const wchar_t* sub) {
        RowLayout r{};
        r.id = id;
        r.kind = ControlKind::Toggle;
        r.isAdvanced = adv;
        r.title = title;
        r.subtitle = sub;
        rows_.push_back(std::move(r));
    };

    // Card 1: 色彩与流动 (8 rows)
    addSeg(SettingId::ColorMode, false, L"色彩模式", L"实时取色自壁纸与当前窗口，或使用内置预设", {L"实时取色", L"预设配色"});
    addSeg(SettingId::ColorPreset, false, L"预设配色", L"预设模式及受限窗口的兜底配色方案", {L"洁白", L"暖阳", L"深夜", L"薄荷"});
    addFloat(SettingId::FlowSpeed, false, L"河流流速", L"丝流在河道内部向右缓慢流淌的速度", 0.10f, 1.00f, 0.01f);
    addFloat(SettingId::Laziness, false, L"涨落慵懒度", L"数值越大，涨退潮与换色过渡越舒缓", 0.40f, 1.60f, 0.02f);
    addInt(SettingId::WindowColorPercent, false, L"窗口色占比", L"默认 40%，调节窗口色与壁纸色的编织浓淡", 10, 75);
    addFloat(SettingId::TideSlopeWidth, false, L"局部水位过渡坡度", L"小窗与分屏波峰向两侧回落的舒缓宽度（最高 5.0）", 0.30f, 5.00f, 0.05f);
    addFloat(SettingId::StreamSharpness, false, L"丝流质感", L"柔雾融合  ↔  清晰编织", 0.00f, 1.00f, 0.02f);
    addInt(SettingId::ColorDebounceLevel, false, L"切色防抖强度", L"0 敏捷不防抖  ↔  10 强防抖过滤画面微动", 0, 10);

    // Card 2: 水面交互与系统 (4 rows)
    addToggle(SettingId::EnableShoreline, false, L"底边流动细河", L"纯桌面静息时在屏幕底边保留 0~5px 微起伏细流");
    addToggle(SettingId::EnableBowWave, false, L"浸水横向壅水", L"浸水小窗横向拖动时前缘微微推浪跟进");
    addToggle(SettingId::EnableTrayClamp, false, L"托盘文字可读性保护", L"在右侧托盘与时间区域平滑压制或托底亮度");
    addToggle(SettingId::AutoStart, false, L"开机自动启动", L"登录 Windows 时自动静默驻留系统托盘");

    // Card 3: 高级微调 (6 rows, collapsed by default)
    addSeg(SettingId::WallpaperSampleAboveTaskbar, true, L"壁纸取色范围", L"是否纳入任务栏正上方临近窄带作顶边衔接", {L"仅任务栏", L"含上方临近区"});
    addSeg(SettingId::WindowSampleMode, true, L"窗口底边框融合", L"应对浅色圆角外壳配深色内容的窗口", {L"融顶 + 内容", L"仅取边框色"});
    addSeg(SettingId::WindowBorderStartPx, true, L"有效底边框起点", L"跳过最底 1px 描边线可避免杂边干扰", {L"0 px", L"1 px"});
    addFloat(SettingId::SubmergedFullDepth, true, L"小窗涨满深度阈值", L"小窗伸入多少倍任务栏高度时局部水位涨满", 0.50f, 1.50f, 0.05f);
    addFloat(SettingId::WindowPigmentStartTide, true, L"窗口色起流时机", L"全屏/分屏涨潮越过该水位后窗口色开始流入", 0.20f, 0.70f, 0.01f);
    addFloat(SettingId::SlopeFlowFollow, true, L"坡面水流线弯折贴合度", L"丝流随局部水位坡面等比压缩弯折的紧贴程度", 0.20f, 1.00f, 0.02f);
}

void SettingsWindow::RecomputeLayout() {
    const float scrollBarReserve = 14.0f;
    const float cardLeft = kOuterPadDip;
    const float cardRight = std::max(cardLeft + 380.0f, clientWidthDip_ - kOuterPadDip - scrollBarReserve);
    const float innerLeft = cardLeft + kCardPadXDip;
    const float innerRight = cardRight - kCardPadXDip;

    float y = 16.0f;

    auto layoutRow = [&](RowLayout& row) {
        const bool isSlider = (row.kind == ControlKind::SliderFloat || row.kind == ControlKind::SliderInt);
        if (isSlider) {
            const float h = row.subtitle.empty() ? kRowSliderCompactHDip : kRowSliderSubHDip;
            row.rowRect = D2D1::RectF(cardLeft, y, cardRight, y + h);

            // Reset icon sits cleanly on top-right beside the value pill
            const float resetRight = innerRight;
            const float resetLeft = resetRight - kResetBtnSizeDip;
            const float resetTop = y + 10.0f;
            row.resetBtnRect = D2D1::RectF(resetLeft, resetTop, resetRight, resetTop + kResetBtnSizeDip);

            // Full-width slider track spans cleanly across bottom half of the row
            const float sliderTop = y + h - 28.0f;
            row.controlRect = D2D1::RectF(innerLeft, sliderTop, innerRight, sliderTop + 22.0f);
            y += h;
        } else {
            const float h = kRowToggleHDip;
            row.rowRect = D2D1::RectF(cardLeft, y, cardRight, y + h);

            const float resetRight = innerRight;
            const float resetLeft = resetRight - kResetBtnSizeDip;
            const float resetTop = y + (h - kResetBtnSizeDip) * 0.5f;
            row.resetBtnRect = D2D1::RectF(resetLeft, resetTop, resetRight, resetTop + kResetBtnSizeDip);

            const float ctrlRight = resetLeft - kResetGapDip;
            float ctrlWidth = 44.0f;
            float ctrlH = 24.0f;
            if (row.kind == ControlKind::Segmented) {
                ctrlWidth = (row.options.size() >= 4) ? 224.0f : 204.0f;
                ctrlH = 30.0f;
            }
            const float ctrlLeft = std::max(innerLeft + 210.0f, ctrlRight - ctrlWidth);
            const float ctrlTop = y + (h - ctrlH) * 0.5f;
            row.controlRect = D2D1::RectF(ctrlLeft, ctrlTop, ctrlRight, ctrlTop + ctrlH);
            y += h;
        }
    };

    // Card 1: rows 0..7
    const float c1Top = y;
    y += kCardHeaderHDip;
    for (int i = 0; i < 8 && i < static_cast<int>(rows_.size()); ++i) {
        layoutRow(rows_[i]);
    }
    y += 4.0f;
    card1Rect_ = D2D1::RectF(cardLeft, c1Top, cardRight, y);
    y += kCardGapDip;

    // Card 2: rows 8..11
    const float c2Top = y;
    y += kCardHeaderHDip;
    for (int i = 8; i < 12 && i < static_cast<int>(rows_.size()); ++i) {
        layoutRow(rows_[i]);
    }
    y += 4.0f;
    card2Rect_ = D2D1::RectF(cardLeft, c2Top, cardRight, y);
    y += kCardGapDip;

    // Card 3: Advanced (collapsible), rows 12..17
    const float c3Top = y;
    advancedHeaderRect_ = D2D1::RectF(cardLeft, c3Top, cardRight, c3Top + 48.0f);
    y += 48.0f;
    if (advancedExpanded_) {
        for (int i = 12; i < static_cast<int>(rows_.size()); ++i) {
            layoutRow(rows_[i]);
        }
        y += 4.0f;
    } else {
        for (int i = 12; i < static_cast<int>(rows_.size()); ++i) {
            rows_[i].rowRect = D2D1::RectF(0, 0, 0, 0);
            rows_[i].controlRect = D2D1::RectF(0, 0, 0, 0);
            rows_[i].resetBtnRect = D2D1::RectF(0, 0, 0, 0);
        }
    }
    card3Rect_ = D2D1::RectF(cardLeft, c3Top, cardRight, y);
    y += 18.0f;

    contentHeightDip_ = y;
    const float viewportH = std::max(1.0f, clientHeightDip_ - kHeaderHeightDip - kFooterHeightDip);
    maxScrollY_ = std::max(0.0f, contentHeightDip_ - viewportH);
    ClampScroll();

    // Scrollbar track & thumb
    const float sbLeft = clientWidthDip_ - 12.0f;
    const float sbRight = clientWidthDip_ - 6.0f;
    scrollbarTrackRect_ = D2D1::RectF(sbLeft, kHeaderHeightDip + 8.0f, sbRight, clientHeightDip_ - kFooterHeightDip - 8.0f);
    if (maxScrollY_ > 1.0f) {
        const float trackH = std::max(20.0f, scrollbarTrackRect_.bottom - scrollbarTrackRect_.top);
        const float thumbH = std::max(32.0f, trackH * (viewportH / contentHeightDip_));
        const float ratio = scrollY_ / maxScrollY_;
        const float thumbTop = scrollbarTrackRect_.top + ratio * (trackH - thumbH);
        scrollbarThumbRect_ = D2D1::RectF(sbLeft, thumbTop, sbRight, thumbTop + thumbH);
    } else {
        scrollbarThumbRect_ = D2D1::RectF(0, 0, 0, 0);
    }

    // Footer buttons (window-space DIPs)
    const float footTop = clientHeightDip_ - kFooterHeightDip;
    const float btnH = 32.0f;
    const float btnY = footTop + (kFooterHeightDip - btnH) * 0.5f;
    footerOpenConfigRect_ = D2D1::RectF(kOuterPadDip, btnY, kOuterPadDip + 104.0f, btnY + btnH);
    footerOpenLogsRect_ = D2D1::RectF(kOuterPadDip + 114.0f, btnY, kOuterPadDip + 218.0f, btnY + btnH);
    footerResetAllRect_ = D2D1::RectF(clientWidthDip_ - kOuterPadDip - 114.0f, btnY, clientWidthDip_ - kOuterPadDip, btnY + btnH);
}

void SettingsWindow::ClampScroll() noexcept {
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);
}

bool SettingsWindow::IsRowModified(SettingId id) const noexcept {
    const AppConfig def{};
    switch (id) {
        case SettingId::ColorMode: return config_.colorMode != def.colorMode;
        case SettingId::ColorPreset: return config_.colorPreset != def.colorPreset;
        case SettingId::FlowSpeed: return !NearlyEqual(config_.flowSpeed, def.flowSpeed);
        case SettingId::Laziness: return !NearlyEqual(config_.laziness, def.laziness);
        case SettingId::WindowColorPercent: return config_.windowColorPercent != def.windowColorPercent;
        case SettingId::TideSlopeWidth: return !NearlyEqual(config_.tideSlopeWidth, def.tideSlopeWidth);
        case SettingId::StreamSharpness: return !NearlyEqual(config_.streamSharpness, def.streamSharpness);
        case SettingId::ColorDebounceLevel: return config_.colorDebounceLevel != def.colorDebounceLevel;
        case SettingId::EnableShoreline: return config_.enableShoreline != def.enableShoreline;
        case SettingId::EnableBowWave: return config_.enableBowWave != def.enableBowWave;
        case SettingId::EnableTrayClamp: return config_.enableTrayClamp != def.enableTrayClamp;
        case SettingId::AutoStart: return autoStartEnabled_ != false;
        case SettingId::WallpaperSampleAboveTaskbar: return config_.wallpaperSampleAboveTaskbar != def.wallpaperSampleAboveTaskbar;
        case SettingId::WindowSampleMode: return config_.windowSampleMode != def.windowSampleMode;
        case SettingId::WindowBorderStartPx: return config_.windowBorderStartPx != def.windowBorderStartPx;
        case SettingId::SubmergedFullDepth: return !NearlyEqual(config_.submergedFullDepth, def.submergedFullDepth);
        case SettingId::WindowPigmentStartTide: return !NearlyEqual(config_.windowPigmentStartTide, def.windowPigmentStartTide);
        case SettingId::SlopeFlowFollow: return !NearlyEqual(config_.slopeFlowFollow, def.slopeFlowFollow);
    }
    return false;
}

bool SettingsWindow::AnySettingModified() const noexcept {
    for (const RowLayout& r : rows_) {
        if (IsRowModified(r.id)) {
            return true;
        }
    }
    return false;
}

float SettingsWindow::GetRowNumericValue(SettingId id) const noexcept {
    switch (id) {
        case SettingId::FlowSpeed: return config_.flowSpeed;
        case SettingId::Laziness: return config_.laziness;
        case SettingId::WindowColorPercent: return static_cast<float>(config_.windowColorPercent);
        case SettingId::TideSlopeWidth: return config_.tideSlopeWidth;
        case SettingId::StreamSharpness: return config_.streamSharpness;
        case SettingId::ColorDebounceLevel: return static_cast<float>(config_.colorDebounceLevel);
        case SettingId::SubmergedFullDepth: return config_.submergedFullDepth;
        case SettingId::WindowPigmentStartTide: return config_.windowPigmentStartTide;
        case SettingId::SlopeFlowFollow: return config_.slopeFlowFollow;
        default: return 0.0f;
    }
}

int SettingsWindow::GetRowSegmentIndex(SettingId id) const noexcept {
    switch (id) {
        case SettingId::ColorMode:
            return (config_.colorMode == "preset") ? 1 : 0;
        case SettingId::ColorPreset:
            if (config_.colorPreset == "warm") return 1;
            if (config_.colorPreset == "dark") return 2;
            if (config_.colorPreset == "mint") return 3;
            return 0;
        case SettingId::WallpaperSampleAboveTaskbar:
            return config_.wallpaperSampleAboveTaskbar ? 1 : 0;
        case SettingId::WindowSampleMode:
            return (config_.windowSampleMode == "edge") ? 1 : 0;
        case SettingId::WindowBorderStartPx:
            return (config_.windowBorderStartPx == 1) ? 1 : 0;
        default:
            return 0;
    }
}

bool SettingsWindow::GetRowToggleValue(SettingId id) const noexcept {
    switch (id) {
        case SettingId::EnableShoreline: return config_.enableShoreline;
        case SettingId::EnableBowWave: return config_.enableBowWave;
        case SettingId::EnableTrayClamp: return config_.enableTrayClamp;
        case SettingId::AutoStart: return autoStartEnabled_;
        default: return false;
    }
}

std::wstring SettingsWindow::FormatRowValue(SettingId id) const {
    std::wostringstream oss;
    oss << std::fixed << std::setprecision(2);
    switch (id) {
        case SettingId::FlowSpeed:
            oss << config_.flowSpeed;
            return oss.str();
        case SettingId::Laziness:
            oss << config_.laziness;
            return oss.str();
        case SettingId::WindowColorPercent:
            return std::to_wstring(config_.windowColorPercent) + L"%";
        case SettingId::TideSlopeWidth:
            oss << config_.tideSlopeWidth;
            return oss.str();
        case SettingId::StreamSharpness:
            return std::to_wstring(static_cast<int>(std::lround(config_.streamSharpness * 100.0f))) + L"%";
        case SettingId::ColorDebounceLevel:
            return std::to_wstring(config_.colorDebounceLevel) + L" 级";
        case SettingId::SubmergedFullDepth:
            return std::to_wstring(static_cast<int>(std::lround(config_.submergedFullDepth * 100.0f))) + L"%";
        case SettingId::WindowPigmentStartTide:
            return std::to_wstring(static_cast<int>(std::lround(config_.windowPigmentStartTide * 100.0f))) + L"%";
        case SettingId::SlopeFlowFollow:
            return std::to_wstring(static_cast<int>(std::lround(config_.slopeFlowFollow * 100.0f))) + L"%";
        default:
            return L"";
    }
}

bool SettingsWindow::ApplySliderFromDipX(int rowIndex, float dipX) {
    if (rowIndex < 0 || rowIndex >= static_cast<int>(rows_.size())) {
        return false;
    }
    const RowLayout& row = rows_[rowIndex];
    const float trackLeft = row.controlRect.left + 8.0f;
    const float trackRight = row.controlRect.right - 8.0f;
    const float t = std::clamp((dipX - trackLeft) / std::max(1.0f, trackRight - trackLeft), 0.0f, 1.0f);
    const float raw = row.minVal + t * (row.maxVal - row.minVal);
    const float snapped = std::clamp(
        std::round(raw / row.stepVal) * row.stepVal,
        row.minVal,
        row.maxVal
    );

    bool changed = false;
    switch (row.id) {
        case SettingId::FlowSpeed:
            changed = !NearlyEqual(config_.flowSpeed, snapped, 1e-4f);
            config_.flowSpeed = snapped;
            break;
        case SettingId::Laziness:
            changed = !NearlyEqual(config_.laziness, snapped, 1e-4f);
            config_.laziness = snapped;
            break;
        case SettingId::WindowColorPercent: {
            const int iv = std::clamp(static_cast<int>(std::lround(snapped)), 10, 75);
            changed = (config_.windowColorPercent != iv);
            config_.windowColorPercent = iv;
            break;
        }
        case SettingId::TideSlopeWidth:
            changed = !NearlyEqual(config_.tideSlopeWidth, snapped, 1e-4f);
            config_.tideSlopeWidth = snapped;
            break;
        case SettingId::StreamSharpness:
            changed = !NearlyEqual(config_.streamSharpness, snapped, 1e-4f);
            config_.streamSharpness = snapped;
            break;
        case SettingId::ColorDebounceLevel: {
            const int iv = std::clamp(static_cast<int>(std::lround(snapped)), 0, 10);
            changed = (config_.colorDebounceLevel != iv);
            config_.colorDebounceLevel = iv;
            break;
        }
        case SettingId::SubmergedFullDepth:
            changed = !NearlyEqual(config_.submergedFullDepth, snapped, 1e-4f);
            config_.submergedFullDepth = snapped;
            break;
        case SettingId::WindowPigmentStartTide:
            changed = !NearlyEqual(config_.windowPigmentStartTide, snapped, 1e-4f);
            config_.windowPigmentStartTide = snapped;
            break;
        case SettingId::SlopeFlowFollow:
            changed = !NearlyEqual(config_.slopeFlowFollow, snapped, 1e-4f);
            config_.slopeFlowFollow = snapped;
            break;
        default:
            break;
    }

    if (changed) {
        NotifyPreviewAndScheduleSave(false);
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
    return changed;
}

void SettingsWindow::ApplySegmentClick(int rowIndex, int segmentIndex) {
    if (rowIndex < 0 || rowIndex >= static_cast<int>(rows_.size()) || segmentIndex < 0) {
        return;
    }
    const RowLayout& row = rows_[rowIndex];
    bool changed = false;
    switch (row.id) {
        case SettingId::ColorMode: {
            const std::string next = (segmentIndex == 1) ? "preset" : "live";
            changed = (config_.colorMode != next);
            config_.colorMode = next;
            break;
        }
        case SettingId::ColorPreset: {
            static const char* kPresets[4] = {"white", "warm", "dark", "mint"};
            const int idx = std::clamp(segmentIndex, 0, 3);
            changed = (config_.colorPreset != kPresets[idx]);
            config_.colorPreset = kPresets[idx];
            break;
        }
        case SettingId::WallpaperSampleAboveTaskbar: {
            const bool next = (segmentIndex == 1);
            changed = (config_.wallpaperSampleAboveTaskbar != next);
            config_.wallpaperSampleAboveTaskbar = next;
            break;
        }
        case SettingId::WindowSampleMode: {
            const std::string next = (segmentIndex == 1) ? "edge" : "hybrid";
            changed = (config_.windowSampleMode != next);
            config_.windowSampleMode = next;
            break;
        }
        case SettingId::WindowBorderStartPx: {
            const int next = (segmentIndex == 1) ? 1 : 0;
            changed = (config_.windowBorderStartPx != next);
            config_.windowBorderStartPx = next;
            break;
        }
        default:
            break;
    }
    if (changed) {
        NotifyPreviewAndScheduleSave(true);
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::ApplyToggleClick(int rowIndex) {
    if (rowIndex < 0 || rowIndex >= static_cast<int>(rows_.size())) {
        return;
    }
    const SettingId id = rows_[rowIndex].id;
    if (id == SettingId::AutoStart) {
        const bool target = !autoStartEnabled_;
        if (callbacks_.onSetAutoStart && callbacks_.onSetAutoStart(target)) {
            autoStartEnabled_ = target;
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    switch (id) {
        case SettingId::EnableShoreline:
            config_.enableShoreline = !config_.enableShoreline;
            break;
        case SettingId::EnableBowWave:
            config_.enableBowWave = !config_.enableBowWave;
            break;
        case SettingId::EnableTrayClamp:
            config_.enableTrayClamp = !config_.enableTrayClamp;
            break;
        default:
            return;
    }
    NotifyPreviewAndScheduleSave(true);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::ResetSingleSetting(SettingId id) {
    if (!IsRowModified(id)) {
        return;
    }
    if (id == SettingId::AutoStart) {
        if (callbacks_.onSetAutoStart && callbacks_.onSetAutoStart(false)) {
            autoStartEnabled_ = false;
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    const AppConfig def{};
    switch (id) {
        case SettingId::ColorMode: config_.colorMode = def.colorMode; break;
        case SettingId::ColorPreset: config_.colorPreset = def.colorPreset; break;
        case SettingId::FlowSpeed: config_.flowSpeed = def.flowSpeed; break;
        case SettingId::Laziness: config_.laziness = def.laziness; break;
        case SettingId::WindowColorPercent: config_.windowColorPercent = def.windowColorPercent; break;
        case SettingId::TideSlopeWidth: config_.tideSlopeWidth = def.tideSlopeWidth; break;
        case SettingId::StreamSharpness: config_.streamSharpness = def.streamSharpness; break;
        case SettingId::ColorDebounceLevel: config_.colorDebounceLevel = def.colorDebounceLevel; break;
        case SettingId::EnableShoreline: config_.enableShoreline = def.enableShoreline; break;
        case SettingId::EnableBowWave: config_.enableBowWave = def.enableBowWave; break;
        case SettingId::EnableTrayClamp: config_.enableTrayClamp = def.enableTrayClamp; break;
        case SettingId::WallpaperSampleAboveTaskbar: config_.wallpaperSampleAboveTaskbar = def.wallpaperSampleAboveTaskbar; break;
        case SettingId::WindowSampleMode: config_.windowSampleMode = def.windowSampleMode; break;
        case SettingId::WindowBorderStartPx: config_.windowBorderStartPx = def.windowBorderStartPx; break;
        case SettingId::SubmergedFullDepth: config_.submergedFullDepth = def.submergedFullDepth; break;
        case SettingId::WindowPigmentStartTide: config_.windowPigmentStartTide = def.windowPigmentStartTide; break;
        case SettingId::SlopeFlowFollow: config_.slopeFlowFollow = def.slopeFlowFollow; break;
        default: break;
    }
    NotifyPreviewAndScheduleSave(true);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::ResetAllSettings() {
    config_ = AppConfig{};
    if (autoStartEnabled_ && callbacks_.onSetAutoStart) {
        if (callbacks_.onSetAutoStart(false)) {
            autoStartEnabled_ = false;
        }
    }
    NotifyPreviewAndScheduleSave(true);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::NotifyPreviewAndScheduleSave(bool commitImmediately) {
    if (callbacks_.onLivePreview) {
        callbacks_.onLivePreview(config_);
    }
    if (commitImmediately) {
        if (hwnd_ != nullptr) {
            ::KillTimer(hwnd_, kTimerDebouncedSave);
        }
        dirtySave_ = false;
        if (callbacks_.onCommitSave) {
            callbacks_.onCommitSave(config_);
        }
    } else {
        dirtySave_ = true;
        if (hwnd_ != nullptr) {
            ::SetTimer(hwnd_, kTimerDebouncedSave, kDebouncedSaveDelayMs, nullptr);
        }
    }
}

void SettingsWindow::FlushPendingSave() {
    if (hwnd_ != nullptr) {
        ::KillTimer(hwnd_, kTimerDebouncedSave);
    }
    if (dirtySave_) {
        dirtySave_ = false;
        if (callbacks_.onCommitSave) {
            callbacks_.onCommitSave(config_);
        }
    }
}

SettingsWindow::HitResult SettingsWindow::HitTest(float dipX, float dipY) const noexcept {
    // 1. Footer buttons (always fixed at bottom)
    if (PointInRect(dipX, dipY, footerOpenConfigRect_)) {
        return {HitZone::FooterOpenConfig, -1, -1};
    }
    if (PointInRect(dipX, dipY, footerOpenLogsRect_)) {
        return {HitZone::FooterOpenLogs, -1, -1};
    }
    if (PointInRect(dipX, dipY, footerResetAllRect_)) {
        return {HitZone::FooterResetAll, -1, -1};
    }

    // 2. Scrollbar thumb
    if (maxScrollY_ > 1.0f && PointInRect(dipX, dipY, scrollbarThumbRect_)) {
        return {HitZone::ScrollbarThumb, -1, -1};
    }

    // 3. Scrollable content area
    if (dipY < kHeaderHeightDip || dipY > clientHeightDip_ - kFooterHeightDip) {
        return {};
    }
    const float contentY = dipY - kHeaderHeightDip + scrollY_;

    if (PointInRect(dipX, contentY, advancedHeaderRect_)) {
        return {HitZone::AdvancedHeader, -1, -1};
    }

    for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
        const RowLayout& row = rows_[i];
        if (row.isAdvanced && !advancedExpanded_) {
            continue;
        }
        if (PointInRect(dipX, contentY, row.resetBtnRect)) {
            return {HitZone::RowReset, i, -1};
        }
        if (PointInRect(dipX, contentY, row.controlRect)) {
            int segIdx = -1;
            if (row.kind == ControlKind::Segmented && !row.options.empty()) {
                const float w = row.controlRect.right - row.controlRect.left;
                const float rel = std::clamp((dipX - row.controlRect.left) / std::max(1.0f, w), 0.0f, 0.9999f);
                segIdx = static_cast<int>(rel * static_cast<float>(row.options.size()));
            }
            return {HitZone::RowControl, i, segIdx};
        }
    }
    return {};
}

bool SettingsWindow::EnsureGraphicsResources() {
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
            LogError("SettingsUI", "D2D1CreateFactory failed: " + Logger::FormatHResult(hr));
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
            LogError("SettingsUI", "DWriteCreateFactory failed: " + Logger::FormatHResult(hr));
            return false;
        }
    }

    auto makeFmt = [&](
        Microsoft::WRL::ComPtr<IDWriteTextFormat>& out,
        DWRITE_FONT_WEIGHT weight,
        float size,
        DWRITE_TEXT_ALIGNMENT hAlign
    ) -> bool {
        if (out) {
            return true;
        }
        const HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Microsoft YaHei UI",
            nullptr,
            weight,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            size,
            L"zh-CN",
            out.ReleaseAndGetAddressOf()
        );
        if (FAILED(hr)) {
            LogError("SettingsUI", "CreateTextFormat failed: " + Logger::FormatHResult(hr));
            return false;
        }
        out->SetTextAlignment(hAlign);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        return true;
    };

    if (!makeFmt(titleFormat_, DWRITE_FONT_WEIGHT_SEMI_BOLD, 19.0f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(sectionFormat_, DWRITE_FONT_WEIGHT_SEMI_BOLD, 13.0f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(labelFormat_, DWRITE_FONT_WEIGHT_MEDIUM, 13.5f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(subFormat_, DWRITE_FONT_WEIGHT_NORMAL, 11.5f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(valueFormat_, DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f, DWRITE_TEXT_ALIGNMENT_CENTER) ||
        !makeFmt(centerSmallFormat_, DWRITE_FONT_WEIGHT_NORMAL, 12.0f, DWRITE_TEXT_ALIGNMENT_CENTER)) {
        return false;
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
            LogError("SettingsUI", "CreateHwndRenderTarget failed: " + Logger::FormatHResult(hr));
            return false;
        }
        renderTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
        renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    }
    return true;
}

void SettingsWindow::DiscardGraphicsResources() {
    renderTarget_.Reset();
    titleFormat_.Reset();
    sectionFormat_.Reset();
    labelFormat_.Reset();
    subFormat_.Reset();
    valueFormat_.Reset();
    centerSmallFormat_.Reset();
    dwriteFactory_.Reset();
    d2dFactory_.Reset();
}

void SettingsWindow::Render() {
    if (!EnsureGraphicsResources()) {
        return;
    }

    const ui::UiThemePalette pal = ui::GetThemePalette(lightTheme_);
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
    renderTarget_->CreateSolidColorBrush(pal.textPrimary, brush.GetAddressOf());
    if (!brush) {
        return;
    }

    renderTarget_->BeginDraw();
    renderTarget_->Clear(pal.windowBg);

    // 1. Clean Pure-White Header with Brand Wave Mark & Bright-Blue Hairline
    brush->SetColor(pal.headerBg);
    renderTarget_->FillRectangle(D2D1::RectF(0.0f, 0.0f, clientWidthDip_, kHeaderHeightDip), brush.Get());

    ui::DrawBrandWaveMark(renderTarget_.Get(), d2dFactory_.Get(), brush.Get(), kOuterPadDip, 19.0f, 36.0f);

    const float titleLeft = kOuterPadDip + 48.0f;
    brush->SetColor(pal.textPrimary);
    const wchar_t* brandName = L"Tintide";
    renderTarget_->DrawTextW(
        brandName,
        static_cast<UINT32>(::wcslen(brandName)),
        titleFormat_.Get(),
        D2D1::RectF(titleLeft, 13.0f, titleLeft + 84.0f, 40.0f),
        brush.Get()
    );

    // Subtle bright-blue outline pill "偏好设置"
    const D2D1_RECT_F badgeRect = D2D1::RectF(titleLeft + 80.0f, 17.5f, titleLeft + 144.0f, 36.5f);
    brush->SetColor(pal.accentSoftBg);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(badgeRect, 9.5f, 9.5f), brush.Get());
    brush->SetColor(pal.border);
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(badgeRect, 9.5f, 9.5f), brush.Get(), 1.0f);
    brush->SetColor(pal.accent);
    const wchar_t* badgeLabel = L"偏好设置";
    renderTarget_->DrawTextW(
        badgeLabel,
        static_cast<UINT32>(::wcslen(badgeLabel)),
        centerSmallFormat_.Get(),
        badgeRect,
        brush.Get()
    );

    brush->SetColor(pal.textSecondary);
    const wchar_t* headerSub = L"拖动即刻预览于任务栏 · 每项右侧小图标可单独恢复默认";
    renderTarget_->DrawTextW(
        headerSub,
        static_cast<UINT32>(::wcslen(headerSub)),
        subFormat_.Get(),
        D2D1::RectF(titleLeft, 41.0f, clientWidthDip_ - kOuterPadDip, 60.0f),
        brush.Get()
    );

    brush->SetColor(pal.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(0.0f, kHeaderHeightDip - 0.5f),
        D2D1::Point2F(clientWidthDip_, kHeaderHeightDip - 0.5f),
        brush.Get(),
        1.0f
    );

    // 2. Scrollable Content Area
    const D2D1_RECT_F clipRect = D2D1::RectF(0.0f, kHeaderHeightDip, clientWidthDip_, clientHeightDip_ - kFooterHeightDip);
    renderTarget_->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_ALIASED);
    renderTarget_->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, kHeaderHeightDip - scrollY_));

    auto drawCardFrame = [&](const D2D1_RECT_F& r) {
        brush->SetColor(pal.cardBg);
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, 12.0f, 12.0f), brush.Get());
        brush->SetColor(pal.border);
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, 12.0f, 12.0f), brush.Get(), 1.0f);
    };

    drawCardFrame(card1Rect_);
    drawCardFrame(card2Rect_);
    drawCardFrame(card3Rect_);

    // Section Headers with restrained bright-blue vertical indicator pill & hairline
    auto drawSectionHeader = [&](const D2D1_RECT_F& cardRect, const wchar_t* text) {
        const float pillX = cardRect.left + kCardPadXDip;
        const float pillY = cardRect.top + 13.0f;
        brush->SetColor(pal.accent);
        renderTarget_->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(pillX, pillY, pillX + 3.0f, pillY + 14.0f), 1.5f, 1.5f),
            brush.Get()
        );
        renderTarget_->DrawTextW(
            text,
            static_cast<UINT32>(::wcslen(text)),
            sectionFormat_.Get(),
            D2D1::RectF(pillX + 10.0f, cardRect.top + 6.0f, cardRect.right - kCardPadXDip, cardRect.top + 34.0f),
            brush.Get()
        );
        brush->SetColor(pal.divider);
        renderTarget_->DrawLine(
            D2D1::Point2F(cardRect.left + kCardPadXDip, cardRect.top + kCardHeaderHDip),
            D2D1::Point2F(cardRect.right - kCardPadXDip, cardRect.top + kCardHeaderHDip),
            brush.Get(),
            1.0f
        );
    };
    drawSectionHeader(card1Rect_, L"色彩与流动");
    drawSectionHeader(card2Rect_, L"水面交互与系统");

    // Collapsible Advanced Header
    if (hovered_.zone == HitZone::AdvancedHeader) {
        brush->SetColor(pal.cardHeaderHover);
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(advancedHeaderRect_, 12.0f, 12.0f), brush.Get());
    }
    {
        const float pillX = advancedHeaderRect_.left + kCardPadXDip;
        const float pillY = advancedHeaderRect_.top + 17.0f;
        brush->SetColor(pal.accent);
        renderTarget_->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(pillX, pillY, pillX + 3.0f, pillY + 14.0f), 1.5f, 1.5f),
            brush.Get()
        );
        renderTarget_->DrawTextW(
            L"高级微调",
            4,
            sectionFormat_.Get(),
            D2D1::RectF(pillX + 10.0f, advancedHeaderRect_.top, pillX + 90.0f, advancedHeaderRect_.bottom),
            brush.Get()
        );
        brush->SetColor(pal.textMuted);
        const wchar_t* advHint = advancedExpanded_ ? L"点击收起高级参数" : L"壁纸/边框取色与水位曲线细节（点击展开）";
        renderTarget_->DrawTextW(
            advHint,
            static_cast<UINT32>(::wcslen(advHint)),
            subFormat_.Get(),
            D2D1::RectF(pillX + 82.0f, advancedHeaderRect_.top, advancedHeaderRect_.right - 40.0f, advancedHeaderRect_.bottom),
            brush.Get()
        );
        brush->SetColor(pal.accent);
        ui::DrawChevronIcon(
            renderTarget_.Get(),
            brush.Get(),
            advancedHeaderRect_.right - 24.0f,
            (advancedHeaderRect_.top + advancedHeaderRect_.bottom) * 0.5f,
            4.6f,
            advancedExpanded_
        );
        if (advancedExpanded_) {
            brush->SetColor(pal.divider);
            renderTarget_->DrawLine(
                D2D1::Point2F(advancedHeaderRect_.left + kCardPadXDip, advancedHeaderRect_.bottom),
                D2D1::Point2F(advancedHeaderRect_.right - kCardPadXDip, advancedHeaderRect_.bottom),
                brush.Get(),
                1.0f
            );
        }
    }

    // Draw all visible rows
    for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
        const RowLayout& row = rows_[i];
        if (row.isAdvanced && !advancedExpanded_) {
            continue;
        }

        const bool isFirstInCard = (i == 0 || i == 8 || i == 12);
        if (!isFirstInCard) {
            brush->SetColor(pal.divider);
            renderTarget_->DrawLine(
                D2D1::Point2F(row.rowRect.left + kCardPadXDip, row.rowRect.top),
                D2D1::Point2F(row.rowRect.right - kCardPadXDip, row.rowRect.top),
                brush.Get(),
                1.0f
            );
        }

        const bool isSlider = (row.kind == ControlKind::SliderFloat || row.kind == ControlKind::SliderInt);
        const bool dimmedPreset = (row.id == SettingId::ColorPreset && config_.colorMode != "preset");
        const float textLeft = row.rowRect.left + kCardPadXDip;

        if (isSlider) {
            // Top-left: Title + Subtitle with ample horizontal room
            const float valuePillW = 56.0f;
            const float valuePillRight = row.resetBtnRect.left - 8.0f;
            const float valuePillLeft = valuePillRight - valuePillW;
            const float textRight = valuePillLeft - 12.0f;

            brush->SetColor(pal.textPrimary);
            renderTarget_->DrawTextW(
                row.title.c_str(),
                static_cast<UINT32>(row.title.size()),
                labelFormat_.Get(),
                D2D1::RectF(textLeft, row.rowRect.top + 8.0f, textRight, row.rowRect.top + 30.0f),
                brush.Get()
            );
            if (!row.subtitle.empty()) {
                brush->SetColor(pal.textSecondary);
                renderTarget_->DrawTextW(
                    row.subtitle.c_str(),
                    static_cast<UINT32>(row.subtitle.size()),
                    subFormat_.Get(),
                    D2D1::RectF(textLeft, row.rowRect.top + 28.0f, textRight, row.rowRect.top + 47.0f),
                    brush.Get()
                );
            }

            // Bright-blue value pill on top-right
            const D2D1_RECT_F pillRect = D2D1::RectF(
                valuePillLeft,
                row.resetBtnRect.top + 2.0f,
                valuePillRight,
                row.resetBtnRect.bottom - 2.0f
            );
            brush->SetColor(pal.accentSoftBg);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(pillRect, 6.0f, 6.0f), brush.Get());
            brush->SetColor(pal.border);
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(pillRect, 6.0f, 6.0f), brush.Get(), 1.0f);

            const std::wstring valStr = FormatRowValue(row.id);
            brush->SetColor(pal.accent);
            renderTarget_->DrawTextW(
                valStr.c_str(),
                static_cast<UINT32>(valStr.size()),
                valueFormat_.Get(),
                pillRect,
                brush.Get()
            );

            // Wide sleek bottom slider
            const float val = GetRowNumericValue(row.id);
            const float ratio = std::clamp((val - row.minVal) / std::max(1e-4f, row.maxVal - row.minVal), 0.0f, 1.0f);
            const float trackLeft = row.controlRect.left + 8.0f;
            const float trackRight = row.controlRect.right - 8.0f;
            const float cy = (row.controlRect.top + row.controlRect.bottom) * 0.5f;
            const float thumbX = trackLeft + ratio * (trackRight - trackLeft);

            brush->SetColor(pal.trackBg);
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(trackLeft, cy - 2.2f, trackRight, cy + 2.2f), 2.2f, 2.2f),
                brush.Get()
            );
            brush->SetColor(pal.accent);
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(trackLeft, cy - 2.2f, thumbX, cy + 2.2f), 2.2f, 2.2f),
                brush.Get()
            );

            const bool thumbHot = (draggingSliderRow_ == i) || (hovered_.zone == HitZone::RowControl && hovered_.rowIndex == i);
            const float r = thumbHot ? 7.5f : 6.5f;
            if (thumbHot) {
                brush->SetColor(pal.accentSoftBg);
                renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), r + 4.0f, r + 4.0f), brush.Get());
            }
            brush->SetColor(pal.cardBg);
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), r, r), brush.Get());
            brush->SetColor(thumbHot ? pal.accentHover : pal.accent);
            renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), r, r), brush.Get(), 2.2f);
        } else {
            // Single-band Toggle / Segmented row
            const float textRight = row.controlRect.left - 14.0f;
            brush->SetColor(dimmedPreset ? pal.textMuted : pal.textPrimary);
            renderTarget_->DrawTextW(
                row.title.c_str(),
                static_cast<UINT32>(row.title.size()),
                labelFormat_.Get(),
                D2D1::RectF(textLeft, row.rowRect.top + 9.0f, textRight, row.rowRect.top + 31.0f),
                brush.Get()
            );
            if (!row.subtitle.empty()) {
                brush->SetColor(pal.textSecondary);
                renderTarget_->DrawTextW(
                    row.subtitle.c_str(),
                    static_cast<UINT32>(row.subtitle.size()),
                    subFormat_.Get(),
                    D2D1::RectF(textLeft, row.rowRect.top + 30.0f, textRight, row.rowRect.bottom - 6.0f),
                    brush.Get()
                );
            }

            if (row.kind == ControlKind::Toggle) {
                const bool on = GetRowToggleValue(row.id);
                const float h = row.controlRect.bottom - row.controlRect.top;
                const float r = h * 0.5f;
                brush->SetColor(on ? pal.accent : pal.switchOffBg);
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.controlRect, r, r), brush.Get());
                if (!on) {
                    brush->SetColor(pal.border);
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(row.controlRect, r, r), brush.Get(), 1.1f);
                }
                const float thumbR = r - 3.8f;
                const float thumbCx = on ? (row.controlRect.right - r) : (row.controlRect.left + r);
                const float thumbCy = (row.controlRect.top + row.controlRect.bottom) * 0.5f;
                brush->SetColor(on ? pal.switchThumb : pal.cardBg);
                renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbCx, thumbCy), thumbR, thumbR), brush.Get());
                if (!on) {
                    brush->SetColor(pal.accent);
                    renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbCx, thumbCy), thumbR, thumbR), brush.Get(), 1.5f);
                }
            } else if (row.kind == ControlKind::Segmented && !row.options.empty()) {
                brush->SetColor(pal.segBg);
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.controlRect, 8.0f, 8.0f), brush.Get());
                brush->SetColor(pal.border);
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(row.controlRect, 8.0f, 8.0f), brush.Get(), 1.0f);

                const int activeIdx = GetRowSegmentIndex(row.id);
                const int count = static_cast<int>(row.options.size());
                const float segW = (row.controlRect.right - row.controlRect.left - 4.0f) / static_cast<float>(count);
                for (int s = 0; s < count; ++s) {
                    const D2D1_RECT_F sr = D2D1::RectF(
                        row.controlRect.left + 2.0f + segW * static_cast<float>(s),
                        row.controlRect.top + 2.0f,
                        row.controlRect.left + 2.0f + segW * static_cast<float>(s + 1),
                        row.controlRect.bottom - 2.0f
                    );
                    const bool isActive = (s == activeIdx);
                    const bool isSegHover = (hovered_.zone == HitZone::RowControl && hovered_.rowIndex == i && hovered_.segmentIndex == s);
                    if (isActive) {
                        brush->SetColor(dimmedPreset ? pal.accentSoftBg : pal.segActiveBg);
                        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sr, 6.0f, 6.0f), brush.Get());
                    } else if (isSegHover) {
                        brush->SetColor(pal.itemHover);
                        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sr, 6.0f, 6.0f), brush.Get());
                    }
                    brush->SetColor(isActive ? (dimmedPreset ? pal.accent : pal.accentText) : pal.textSecondary);
                    renderTarget_->DrawTextW(
                        row.options[s].c_str(),
                        static_cast<UINT32>(row.options[s].size()),
                        centerSmallFormat_.Get(),
                        sr,
                        brush.Get()
                    );
                }
            }
        }

        // Per-item Reset-to-Default icon button
        const bool modified = IsRowModified(row.id);
        const bool resetHover = modified && (hovered_.zone == HitZone::RowReset && hovered_.rowIndex == i);
        if (resetHover) {
            brush->SetColor(pal.itemHover);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.resetBtnRect, 6.0f, 6.0f), brush.Get());
        }
        brush->SetColor(modified ? pal.resetActive : pal.resetMuted);
        ui::DrawResetIcon(
            renderTarget_.Get(),
            d2dFactory_.Get(),
            brush.Get(),
            (row.resetBtnRect.left + row.resetBtnRect.right) * 0.5f,
            (row.resetBtnRect.top + row.resetBtnRect.bottom) * 0.5f,
            5.6f
        );
    }

    renderTarget_->SetTransform(D2D1::Matrix3x2F::Identity());
    renderTarget_->PopAxisAlignedClip();

    // 3. Scrollbar thumb
    if (maxScrollY_ > 1.0f) {
        brush->SetColor(pal.scrollbarThumb);
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(scrollbarThumbRect_, 3.0f, 3.0f), brush.Get());
    }

    // 4. Clean Pure-White Footer Bar with Bright-Blue Hairline
    const float footTop = clientHeightDip_ - kFooterHeightDip;
    brush->SetColor(pal.headerBg);
    renderTarget_->FillRectangle(D2D1::RectF(0.0f, footTop, clientWidthDip_, clientHeightDip_), brush.Get());
    brush->SetColor(pal.border);
    renderTarget_->DrawLine(D2D1::Point2F(0.0f, footTop + 0.5f), D2D1::Point2F(clientWidthDip_, footTop + 0.5f), brush.Get(), 1.0f);

    auto drawFooterButton = [&](const D2D1_RECT_F& r, const wchar_t* label, bool hot, bool emphasized) {
        brush->SetColor(hot ? pal.itemHover : pal.cardBg);
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, 7.0f, 7.0f), brush.Get());
        brush->SetColor((emphasized || hot) ? pal.accent : pal.border);
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, 7.0f, 7.0f), brush.Get(), 1.0f);
        brush->SetColor((emphasized || hot) ? pal.accent : pal.textSecondary);
        renderTarget_->DrawTextW(label, static_cast<UINT32>(::wcslen(label)), centerSmallFormat_.Get(), r, brush.Get());
    };

    drawFooterButton(footerOpenConfigRect_, L"打开配置文件", hovered_.zone == HitZone::FooterOpenConfig, false);
    drawFooterButton(footerOpenLogsRect_, L"打开日志目录", hovered_.zone == HitZone::FooterOpenLogs, false);
    drawFooterButton(footerResetAllRect_, L"全部恢复默认", hovered_.zone == HitZone::FooterResetAll, AnySettingModified());

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        renderTarget_.Reset();
    }
}

LRESULT CALLBACK SettingsWindow::SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SettingsWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<SettingsWindow*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<SettingsWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self != nullptr) {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT SettingsWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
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

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            const DWORD style = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_STYLE));
            RECT minRc{0, 0, DipToPx(kMinWidthDip, dpi_), DipToPx(kMinHeightDip, dpi_)};
            ::AdjustWindowRectExForDpi(&minRc, style, FALSE, 0, dpi_);
            mmi->ptMinTrackSize.x = minRc.right - minRc.left;
            mmi->ptMinTrackSize.y = minRc.bottom - minRc.top;
            return 0;
        }

        case WM_SIZE: {
            const UINT pxW = static_cast<UINT>(LOWORD(lParam));
            const UINT pxH = static_cast<UINT>(HIWORD(lParam));
            if (pxW > 0 && pxH > 0) {
                clientWidthDip_ = static_cast<float>(pxW) * 96.0f / static_cast<float>(dpi_);
                clientHeightDip_ = static_cast<float>(pxH) * 96.0f / static_cast<float>(dpi_);
                if (renderTarget_) {
                    renderTarget_->Resize(D2D1::SizeU(pxW, pxH));
                }
                RecomputeLayout();
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_DPICHANGED: {
            dpi_ = std::max<UINT>(96u, static_cast<UINT>(HIWORD(wParam)));
            if (renderTarget_) {
                renderTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
            }
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested != nullptr) {
                ::SetWindowPos(
                    hwnd,
                    nullptr,
                    suggested->left,
                    suggested->top,
                    suggested->right - suggested->left,
                    suggested->bottom - suggested->top,
                    SWP_NOZORDER | SWP_NOACTIVATE
                );
            }
            RecomputeLayout();
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            scrollY_ -= static_cast<float>(delta) * 0.42f;
            ClampScroll();
            RecomputeLayout();
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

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
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;

            if (draggingSliderRow_ >= 0) {
                ApplySliderFromDipX(draggingSliderRow_, dipX);
                return 0;
            }
            if (draggingScrollbar_ && maxScrollY_ > 1.0f) {
                const float trackH = std::max(1.0f, scrollbarTrackRect_.bottom - scrollbarTrackRect_.top);
                const float thumbH = scrollbarThumbRect_.bottom - scrollbarThumbRect_.top;
                const float usable = std::max(1.0f, trackH - thumbH);
                const float deltaY = dipY - scrollbarDragStartY_;
                scrollY_ = scrollbarDragStartScroll_ + (deltaY / usable) * maxScrollY_;
                ClampScroll();
                RecomputeLayout();
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            const HitResult hit = HitTest(dipX, dipY);
            if (hit.zone != hovered_.zone || hit.rowIndex != hovered_.rowIndex || hit.segmentIndex != hovered_.segmentIndex) {
                hovered_ = hit;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            mouseTracked_ = false;
            if (hovered_.zone != HitZone::None) {
                hovered_ = {};
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_LBUTTONDOWN: {
            const float scale = 96.0f / static_cast<float>(dpi_);
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;
            const HitResult hit = HitTest(dipX, dipY);

            if (hit.zone == HitZone::ScrollbarThumb) {
                draggingScrollbar_ = true;
                scrollbarDragStartY_ = dipY;
                scrollbarDragStartScroll_ = scrollY_;
                ::SetCapture(hwnd);
                return 0;
            }
            if (hit.zone == HitZone::AdvancedHeader) {
                advancedExpanded_ = !advancedExpanded_;
                RecomputeLayout();
                ::InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (hit.zone == HitZone::RowReset && hit.rowIndex >= 0) {
                ResetSingleSetting(rows_[hit.rowIndex].id);
                return 0;
            }
            if (hit.zone == HitZone::RowControl && hit.rowIndex >= 0) {
                const RowLayout& row = rows_[hit.rowIndex];
                if (row.kind == ControlKind::SliderFloat || row.kind == ControlKind::SliderInt) {
                    draggingSliderRow_ = hit.rowIndex;
                    ::SetCapture(hwnd);
                    ApplySliderFromDipX(draggingSliderRow_, dipX);
                } else if (row.kind == ControlKind::Toggle) {
                    ApplyToggleClick(hit.rowIndex);
                } else if (row.kind == ControlKind::Segmented) {
                    ApplySegmentClick(hit.rowIndex, hit.segmentIndex);
                }
                return 0;
            }
            if (hit.zone == HitZone::FooterOpenConfig) {
                if (callbacks_.onOpenConfigFile) {
                    callbacks_.onOpenConfigFile();
                }
                return 0;
            }
            if (hit.zone == HitZone::FooterOpenLogs) {
                if (callbacks_.onOpenLogDir) {
                    callbacks_.onOpenLogDir();
                }
                return 0;
            }
            if (hit.zone == HitZone::FooterResetAll) {
                ResetAllSettings();
                return 0;
            }
            return 0;
        }

        case WM_LBUTTONUP:
            if (draggingSliderRow_ >= 0) {
                draggingSliderRow_ = -1;
                ::ReleaseCapture();
                FlushPendingSave();
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            if (draggingScrollbar_) {
                draggingScrollbar_ = false;
                ::ReleaseCapture();
            }
            return 0;

        case WM_CAPTURECHANGED:
            if (draggingSliderRow_ >= 0) {
                draggingSliderRow_ = -1;
                FlushPendingSave();
            }
            draggingScrollbar_ = false;
            return 0;

        case WM_TIMER:
            if (wParam == kTimerDebouncedSave) {
                FlushPendingSave();
                return 0;
            }
            return 0;

        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            return 0;

        case WM_CLOSE:
            FlushPendingSave();
            ::DestroyWindow(hwnd);
            return 0;

        case WM_NCDESTROY:
            ::KillTimer(hwnd, kTimerDebouncedSave);
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            hwnd_ = nullptr;
            DiscardGraphicsResources();
            LogInfo("SettingsUI", "Closed settings window and released all D2D/DWrite resources.");
            return 0;

        default:
            return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace tintide
