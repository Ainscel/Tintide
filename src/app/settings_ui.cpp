#include "app/settings_ui.hpp"

#include "app/resource.h"
#include "app/ui_theme.hpp"
#include "core/logger.hpp"
#include "core/raii.hpp"
#include "core/version.hpp"

#include <wincodec.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace tintide {

namespace {

constexpr wchar_t kSettingsWindowClass[] = L"TintideSettingsWindow";
constexpr const wchar_t* kAppVersionLabel = tintide::kAppVersionLabelWide;
constexpr UINT_PTR kTimerDebouncedSave = 101;
constexpr UINT kDebouncedSaveDelayMs = 250;

constexpr float kDefaultWidthDip = 820.0f;
constexpr float kDefaultHeightDip = 540.0f;
constexpr float kMinWidthDip = 720.0f;
constexpr float kMinHeightDip = 480.0f;

constexpr float kSidebarWidthDip = 196.0f;
constexpr float kPageHeaderHeightDip = 70.0f;
constexpr float kContentPadLeftDip = 30.0f;
constexpr float kContentPadRightDip = 28.0f;
constexpr float kScrollbarReserveDip = 12.0f;
constexpr float kGroupHeaderHDip = 32.0f;
constexpr float kCollapsibleHeaderHDip = 36.0f;
constexpr float kGroupGapDip = 18.0f;
constexpr float kRowHeightDip = 58.0f;
constexpr float kResetBtnSizeDip = 24.0f;
constexpr float kResetSlotWidthDip = 30.0f;
constexpr float kSliderWidthDip = 166.0f;
constexpr float kValueWidthDip = 46.0f;
constexpr float kRangeValueWidthDip = 58.0f;

int DipToPx(float dip, UINT dpi) noexcept {
    return static_cast<int>(std::lround(dip * static_cast<float>(dpi) / 96.0f));
}

bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

bool NearlyEqual(float a, float b, float eps = 0.004f) noexcept {
    return std::abs(a - b) <= eps;
}

Microsoft::WRL::ComPtr<ID2D1Bitmap> LoadBrandLogoBitmap(ID2D1RenderTarget* rt) {
    if (rt == nullptr) {
        return nullptr;
    }

    constexpr int kLogoIconSizePx = 128;
    UniqueIcon icon(static_cast<HICON>(::LoadImageW(
        ::GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(IDI_TINTIDE_APP),
        IMAGE_ICON,
        kLogoIconSizePx,
        kLogoIconSizePx,
        LR_DEFAULTCOLOR
    )));
    if (!icon) {
        LogWarn(
            "SettingsUI",
            "LoadImageW(IDI_TINTIDE_APP, 128px) for brand logo failed: " +
                Logger::FormatWin32Error(::GetLastError())
        );
        return nullptr;
    }

    Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory;
    HRESULT hr = ::CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(wicFactory.GetAddressOf())
    );
    if (FAILED(hr) || !wicFactory) {
        LogWarn("SettingsUI", "CoCreateInstance(CLSID_WICImagingFactory) failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    Microsoft::WRL::ComPtr<IWICBitmap> wicBitmap;
    hr = wicFactory->CreateBitmapFromHICON(icon.Get(), wicBitmap.GetAddressOf());
    if (FAILED(hr) || !wicBitmap) {
        LogWarn("SettingsUI", "IWICImagingFactory::CreateBitmapFromHICON failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    hr = wicFactory->CreateFormatConverter(converter.GetAddressOf());
    if (FAILED(hr) || !converter) {
        LogWarn("SettingsUI", "IWICImagingFactory::CreateFormatConverter failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    hr = converter->Initialize(
        wicBitmap.Get(),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeMedianCut
    );
    if (FAILED(hr)) {
        LogWarn("SettingsUI", "IWICFormatConverter::Initialize(32bppPBGRA) failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    Microsoft::WRL::ComPtr<ID2D1Bitmap> d2dBitmap;
    hr = rt->CreateBitmapFromWicBitmap(converter.Get(), nullptr, d2dBitmap.GetAddressOf());
    if (FAILED(hr) || !d2dBitmap) {
        LogWarn("SettingsUI", "ID2D1RenderTarget::CreateBitmapFromWicBitmap failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }
    return d2dBitmap;
}

Microsoft::WRL::ComPtr<ID2D1Bitmap> LoadAboutBannerBitmap(ID2D1RenderTarget* rt) {
    if (rt == nullptr) {
        return nullptr;
    }

    const HMODULE hMod = ::GetModuleHandleW(nullptr);
    const HRSRC resInfo = ::FindResourceW(hMod, MAKEINTRESOURCEW(IDR_TINTIDE_BANNER), RT_RCDATA);
    if (resInfo == nullptr) {
        LogWarn(
            "SettingsUI",
            "FindResourceW(IDR_TINTIDE_BANNER) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return nullptr;
    }

    const DWORD resSize = ::SizeofResource(hMod, resInfo);
    const HGLOBAL resHandle = ::LoadResource(hMod, resInfo);
    const void* resData = (resHandle != nullptr) ? ::LockResource(resHandle) : nullptr;
    if (resSize == 0 || resData == nullptr) {
        LogWarn(
            "SettingsUI",
            "LoadResource/LockResource(IDR_TINTIDE_BANNER) failed: " + Logger::FormatWin32Error(::GetLastError())
        );
        return nullptr;
    }

    Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory;
    HRESULT hr = ::CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(wicFactory.GetAddressOf())
    );
    if (FAILED(hr) || !wicFactory) {
        LogWarn("SettingsUI", "CoCreateInstance(CLSID_WICImagingFactory) for banner failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    Microsoft::WRL::ComPtr<IWICStream> stream;
    hr = wicFactory->CreateStream(stream.GetAddressOf());
    if (FAILED(hr) || !stream) {
        LogWarn("SettingsUI", "IWICImagingFactory::CreateStream for banner failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    hr = stream->InitializeFromMemory(
        static_cast<WICInProcPointer>(const_cast<void*>(resData)),
        resSize
    );
    if (FAILED(hr)) {
        LogWarn("SettingsUI", "IWICStream::InitializeFromMemory for banner failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    hr = wicFactory->CreateDecoderFromStream(
        stream.Get(),
        nullptr,
        WICDecodeMetadataCacheOnLoad,
        decoder.GetAddressOf()
    );
    if (FAILED(hr) || !decoder) {
        LogWarn("SettingsUI", "IWICImagingFactory::CreateDecoderFromStream for banner failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, frame.GetAddressOf());
    if (FAILED(hr) || !frame) {
        LogWarn("SettingsUI", "IWICBitmapDecoder::GetFrame(0) for banner failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    hr = wicFactory->CreateFormatConverter(converter.GetAddressOf());
    if (FAILED(hr) || !converter) {
        LogWarn("SettingsUI", "IWICImagingFactory::CreateFormatConverter for banner failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    hr = converter->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppPBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0,
        WICBitmapPaletteTypeMedianCut
    );
    if (FAILED(hr)) {
        LogWarn("SettingsUI", "IWICFormatConverter::Initialize(32bppPBGRA) for banner failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }

    Microsoft::WRL::ComPtr<ID2D1Bitmap> d2dBitmap;
    hr = rt->CreateBitmapFromWicBitmap(converter.Get(), nullptr, d2dBitmap.GetAddressOf());
    if (FAILED(hr) || !d2dBitmap) {
        LogWarn("SettingsUI", "ID2D1RenderTarget::CreateBitmapFromWicBitmap for banner failed: " + Logger::FormatHResult(hr));
        return nullptr;
    }
    return d2dBitmap;
}

const wchar_t* GetNavLabel(int index) noexcept {
    switch (index) {
        case 0: return L"色彩外观";
        case 1: return L"流动效果";
        case 2: return L"交互响应";
        case 3: return L"系统设置";
        case 4: return L"关于";
        default: return L"";
    }
}

const wchar_t* GetTabSubtitle(int index) noexcept {
    switch (index) {
        case 0: return L"设置颜色来源、窗口颜色占比与任务栏文字清晰度";
        case 1: return L"调整河流的流动速度、柔和质感与纯桌面时的底边细河";
        case 2: return L"设置拖入窗口、鼠标划过或播放音乐时，颜色河的互动效果";
        case 3: return L"管理开机自启、配置文件、运行日志与恢复默认";
        case 4: return L"查看版本信息、开源仓库与软件更新";
        default: return L"";
    }
}

bool IsUpdateActionDisabled(const UpdateStatus& status) noexcept {
    return status.phase == UpdatePhase::Checking ||
           status.phase == UpdatePhase::Downloading ||
           status.phase == UpdatePhase::Verifying ||
           status.phase == UpdatePhase::LaunchingInstaller;
}

bool IsUpdateActionPrimary(const UpdateStatus& status) noexcept {
    return status.phase == UpdatePhase::UpdateAvailable ||
           status.phase == UpdatePhase::ReadyToInstall;
}

std::wstring FormatBytesMb(std::uint64_t bytes) {
    std::wostringstream oss;
    oss << std::fixed << std::setprecision(1) << (static_cast<double>(bytes) / (1024.0 * 1024.0));
    return oss.str();
}

std::wstring FormatPerformanceModeSubtitle(const std::string& mode) {
    if (mode == "eco") {
        return L"交互 30 / 静息 20 fps，兼顾流畅与功耗";
    }
    if (mode == "ultra_eco") {
        return L"全程 15 fps，最低 GPU 占用";
    }
    return L"交互 60 / 静息 30 fps，动画最丝滑";
}

std::wstring FormatWallpaperSampleModeSubtitle(const std::string& mode) {
    if (mode == "whole") {
        return L"按整张壁纸的主色调取色";
    }
    if (mode == "focal") {
        return L"自动提取整张壁纸中最醒目的视觉焦点色";
    }
    return L"只提取任务栏范围内的壁纸颜色";
}

std::wstring FormatUpdateSubtitle(const UpdateStatus& status) {
    const std::wstring tagW = Logger::Utf8ToWide(status.availableTagName);
    switch (status.phase) {
        case UpdatePhase::Idle:
            return std::wstring(L"当前版本 ") + kAppVersionLabel + L" · 点击在线检测 GitHub Releases 新版本";
        case UpdatePhase::Checking:
            return L"正在连接 GitHub 检查最新版本…";
        case UpdatePhase::UpToDate:
            return std::wstring(L"当前已是最新版本（") + kAppVersionLabel + L"）";
        case UpdatePhase::UpdateAvailable:
            return L"发现新版本 " + tagW + L"（当前 " + kAppVersionLabel + L"）· 支持一键静默升级";
        case UpdatePhase::Downloading: {
            if (status.totalBytes > 0) {
                const auto pct = std::min<std::uint64_t>(100u, (status.downloadedBytes * 100u) / status.totalBytes);
                return L"正在下载 " + tagW + L"（" + std::to_wstring(pct) + L"% · " +
                       FormatBytesMb(status.downloadedBytes) + L" / " + FormatBytesMb(status.totalBytes) + L" MB）…";
            }
            return L"正在下载 " + tagW + L"（已下载 " + FormatBytesMb(status.downloadedBytes) + L" MB）…";
        }
        case UpdatePhase::Verifying:
            return L"正在校验 " + tagW + L" 安装包 SHA-256 完整性…";
        case UpdatePhase::ReadyToInstall:
            if (!status.detailMessage.empty()) {
                return status.detailMessage;
            }
            return L"新版本 " + tagW + L" 已下载并完成 SHA-256 校验，可立即安装";
        case UpdatePhase::LaunchingInstaller:
            if (!status.detailMessage.empty()) {
                return status.detailMessage;
            }
            return L"正在拉起安装程序，请在系统提示中允许管理员权限…";
        case UpdatePhase::Failed:
            if (!status.errorMessage.empty()) {
                return status.errorMessage;
            }
            return L"检查更新失败，可前往 GitHub 手动下载";
    }
    return L"";
}

std::wstring FormatUpdateActionLabel(const UpdateStatus& status) {
    switch (status.phase) {
        case UpdatePhase::Idle:
        case UpdatePhase::UpToDate:
            return L"检查更新";
        case UpdatePhase::Checking:
            return L"检查中…";
        case UpdatePhase::UpdateAvailable:
            return L"下载并更新";
        case UpdatePhase::Downloading:
            return L"下载中…";
        case UpdatePhase::Verifying:
            return L"校验中…";
        case UpdatePhase::ReadyToInstall:
            return L"立即安装";
        case UpdatePhase::LaunchingInstaller:
            return L"正在安装…";
        case UpdatePhase::Failed:
            return status.hasAvailableUpdate ? L"重试更新" : L"重新检查";
    }
    return L"检查更新";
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
    wc.hIcon = static_cast<HICON>(::LoadImageW(
        hInst,
        MAKEINTRESOURCEW(IDI_TINTIDE_APP),
        IMAGE_ICON,
        ::GetSystemMetrics(SM_CXICON),
        ::GetSystemMetrics(SM_CYICON),
        LR_DEFAULTCOLOR | LR_SHARED
    ));
    wc.hIconSm = static_cast<HICON>(::LoadImageW(
        hInst,
        MAKEINTRESOURCEW(IDI_TINTIDE_APP),
        IMAGE_ICON,
        ::GetSystemMetrics(SM_CXSMICON),
        ::GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED
    ));
    if (wc.hIcon == nullptr || wc.hIconSm == nullptr) {
        LogWarn("SettingsUI", "LoadImageW(IDI_TINTIDE_APP) returned null: " + Logger::FormatWin32Error(::GetLastError()));
    }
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
    const UpdateStatus& initialUpdateStatus,
    SettingsUiCallbacks callbacks
) {
    callbacks_ = std::move(callbacks);
    config_ = initialConfig;
    updateStatus_ = initialUpdateStatus;
    lightTheme_ = lightTheme;
    if (callbacks_.onQueryAutoStart) {
        autoStartEnabled_ = callbacks_.onQueryAutoStart();
    }

    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ui::ApplyWin11WindowChrome(hwnd_, lightTheme_, false);
        RecomputeLayout();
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

    const int maxW = std::max(560, static_cast<int>(workArea.right - workArea.left) - 40);
    const int maxH = std::max(440, static_cast<int>(workArea.bottom - workArea.top) - 40);
    const int winW = std::min(static_cast<int>(desired.right - desired.left), maxW);
    const int winH = std::min(static_cast<int>(desired.bottom - desired.top), maxH);
    const int winX = workArea.left + ((workArea.right - workArea.left) - winW) / 2;
    const int winY = workArea.top + ((workArea.bottom - workArea.top) - winH) / 2;

    activeTab_ = NavTab::Color;
    for (bool& expanded : groupExpanded_) {
        expanded = false;
    }
    scrollY_ = 0.0f;
    hovered_ = {};
    hoveredRowIndex_ = -1;
    draggingSliderRow_ = -1;
    draggingRangeThumb_ = -1;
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
    LogInfo("SettingsUI", "Opened modern flat-light 5-tab settings window (820x540 DIP).");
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
        RecomputeLayout();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::SyncUpdateStatus(const UpdateStatus& status) {
    updateStatus_ = status;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        RecomputeLayout();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::SelectAboutTab() {
    if (activeTab_ == NavTab::About) {
        return;
    }
    activeTab_ = NavTab::About;
    scrollY_ = 0.0f;
    hovered_ = {};
    hoveredRowIndex_ = -1;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        RecomputeLayout();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::BuildRowDescriptors() {
    rows_.clear();
    rows_.reserve(32);

    auto addSeg = [&](NavTab tab, const wchar_t* grp, SettingId id, const wchar_t* title, const wchar_t* sub, std::vector<std::wstring> opts, CollapsibleGroup parent = CollapsibleGroup::None) {
        RowLayout r{};
        r.tab = tab;
        r.groupTitle = grp;
        r.id = id;
        r.kind = ControlKind::Segmented;
        r.parentGroup = parent;
        r.title = title;
        r.subtitle = sub;
        r.options = std::move(opts);
        rows_.push_back(std::move(r));
    };
    auto addFloat = [&](NavTab tab, const wchar_t* grp, SettingId id, const wchar_t* title, const wchar_t* sub, float mn, float mx, float st, CollapsibleGroup parent = CollapsibleGroup::None) {
        RowLayout r{};
        r.tab = tab;
        r.groupTitle = grp;
        r.id = id;
        r.kind = ControlKind::SliderFloat;
        r.parentGroup = parent;
        r.title = title;
        r.subtitle = sub;
        r.minVal = mn;
        r.maxVal = mx;
        r.stepVal = st;
        rows_.push_back(std::move(r));
    };
    auto addInt = [&](NavTab tab, const wchar_t* grp, SettingId id, const wchar_t* title, const wchar_t* sub, int mn, int mx, CollapsibleGroup parent = CollapsibleGroup::None) {
        RowLayout r{};
        r.tab = tab;
        r.groupTitle = grp;
        r.id = id;
        r.kind = ControlKind::SliderInt;
        r.parentGroup = parent;
        r.title = title;
        r.subtitle = sub;
        r.minVal = static_cast<float>(mn);
        r.maxVal = static_cast<float>(mx);
        r.stepVal = 1.0f;
        rows_.push_back(std::move(r));
    };
    auto addRangeInt = [&](NavTab tab, const wchar_t* grp, SettingId id, const wchar_t* title, const wchar_t* sub, int mn, int mx, CollapsibleGroup parent = CollapsibleGroup::None) {
        RowLayout r{};
        r.tab = tab;
        r.groupTitle = grp;
        r.id = id;
        r.kind = ControlKind::RangeSliderInt;
        r.parentGroup = parent;
        r.title = title;
        r.subtitle = sub;
        r.minVal = static_cast<float>(mn);
        r.maxVal = static_cast<float>(mx);
        r.stepVal = 1.0f;
        rows_.push_back(std::move(r));
    };
    auto addToggle = [&](NavTab tab, const wchar_t* grp, SettingId id, const wchar_t* title, const wchar_t* sub, bool placeholder = false, const wchar_t* badge = L"", CollapsibleGroup parent = CollapsibleGroup::None) {
        RowLayout r{};
        r.tab = tab;
        r.groupTitle = grp;
        r.id = id;
        r.kind = ControlKind::Toggle;
        r.parentGroup = parent;
        r.title = title;
        r.subtitle = sub;
        r.isPlaceholder = placeholder;
        r.badgeLabel = badge;
        r.hasReset = !placeholder;
        rows_.push_back(std::move(r));
    };
    auto addAction = [&](NavTab tab, const wchar_t* grp, SettingId id, const wchar_t* title, const wchar_t* sub, const wchar_t* btnLabel, bool placeholder = false, const wchar_t* badge = L"", bool extLink = false) {
        RowLayout r{};
        r.tab = tab;
        r.groupTitle = grp;
        r.id = id;
        r.kind = ControlKind::ActionButton;
        r.title = title;
        r.subtitle = sub;
        r.actionLabel = btnLabel;
        r.isPlaceholder = placeholder;
        r.badgeLabel = badge;
        r.isExternalLink = extLink;
        r.hasReset = false;
        rows_.push_back(std::move(r));
    };
    auto addCollapsible = [&](NavTab tab, CollapsibleGroup group, const wchar_t* title) {
        RowLayout r{};
        r.tab = tab;
        r.id = SettingId::None;
        r.kind = ControlKind::CollapsibleHeader;
        r.collapsibleGroup = group;
        r.title = title;
        r.hasReset = false;
        rows_.push_back(std::move(r));
    };

    // 1. 色彩外观
    addSeg(NavTab::Color, L"颜色来源", SettingId::ColorMode, L"色彩模式", L"自动从壁纸与窗口取色，或使用固定配色", {L"实时取色", L"固定配色"});
    addSeg(NavTab::Color, L"", SettingId::WallpaperSampleMode, L"壁纸取色范围", L"", {L"仅任务栏", L"整个壁纸", L"视觉重点"});
    addSeg(NavTab::Color, L"", SettingId::WallpaperColorPreset, L"固定壁纸色", L"选择固定的底色壁纸配色方案", {L"晴空", L"暖阳", L"深夜", L"薄荷"});
    addSeg(NavTab::Color, L"", SettingId::ColorPreset, L"固定窗口色", L"选择固定的窗口水流配色方案", {L"洁白", L"暖阳", L"深夜", L"薄荷"});
    addInt(NavTab::Color, L"窗口融合", SettingId::WindowColorPercent, L"窗口颜色占比", L"窗口颜色与壁纸颜色混合时的浓淡比例（默认 40%）", 10, 75);
    addInt(NavTab::Color, L"", SettingId::ColorDebounceLevel, L"防频繁换色", L"数值越高，越不容易因页面滚动或画面微动而误换色", 0, 10);
    addSeg(NavTab::Color, L"文字清晰度", SettingId::TrayReadabilityMode, L"托盘与时间文字保护", L"避免右侧托盘图标和时间文字在亮色背景下看不清", {L"关闭", L"文字阴影", L"柔化背景"});
    addCollapsible(NavTab::Color, CollapsibleGroup::ColorFineTune, L"取色微调");
    addSeg(NavTab::Color, L"", SettingId::WindowSampleMode, L"带边框窗口取色", L"窗口外框与内容颜色不同时，是否混入内部页面颜色", {L"边框 + 内容", L"仅取边框"}, CollapsibleGroup::ColorFineTune);
    addSeg(NavTab::Color, L"", SettingId::WindowBorderStartPx, L"跳过窗口底边描边", L"取色时避开窗口最底端 1 像素细边，减少杂色干扰", {L"不跳过", L"跳过 1 px"}, CollapsibleGroup::ColorFineTune);
    addFloat(NavTab::Color, L"", SettingId::WindowPigmentStartTide, L"全屏窗口色出现时机", L"涨潮超过该高度后，再开始流入窗口颜色", 0.20f, 0.70f, 0.01f, CollapsibleGroup::ColorFineTune);

    // 2. 流动效果
    addFloat(NavTab::Flow, L"流动与质感", SettingId::FlowSpeed, L"河流流速", L"色彩丝流向右缓缓流淌的速度", 0.10f, 1.00f, 0.01f);
    addFloat(NavTab::Flow, L"", SettingId::StreamSharpness, L"丝流质感", L"柔雾融合  ↔  清晰编织", 0.00f, 1.00f, 0.02f);
    addFloat(NavTab::Flow, L"", SettingId::Laziness, L"涨落舒缓度", L"数值越大，水位涨退与换色过渡越从容缓慢", 0.40f, 1.60f, 0.02f);
    addToggle(NavTab::Flow, L"纯桌面时", SettingId::EnableShoreline, L"底边流动细河", L"回到桌面时，在屏幕最底边保留一条微微起伏的细水带");
    addRangeInt(NavTab::Flow, L"", SettingId::ShorelineHeightRange, L"细河高度范围", L"设置底边细河起伏的最低与最高高度", 0, 20);
    addCollapsible(NavTab::Flow, CollapsibleGroup::FlowFineTune, L"流动微调");
    addFloat(NavTab::Flow, L"", SettingId::SlopeFlowFollow, L"水流随波峰弯曲程度", L"水面起伏时，彩色丝流跟着波峰一起弯曲贴合的程度", 0.20f, 1.00f, 0.02f, CollapsibleGroup::FlowFineTune);

    // 3. 交互响应
    addToggle(NavTab::Interaction, L"涨水触发条件", SettingId::EnableSnapTide, L"分屏贴靠时涨水", L"使用系统左右分屏或贴边分屏时，对应区域自动涨满水");
    addToggle(NavTab::Interaction, L"", SettingId::EnableWindowDipTide, L"小窗拖入任务栏时涨水", L"将普通窗口拖进任务栏区域时，下方水面随之涨起；关闭后仅全屏和分屏会涨水");
    addSeg(NavTab::Interaction, L"", SettingId::WindowDipTriggerMode, L"小窗涨水触发位置", L"选择窗口拖到哪里时开始涨水", {L"越过上边缘", L"越过下边缘"});
    addFloat(NavTab::Interaction, L"水浪与形态", SettingId::TideSlopeWidth, L"局部涨水两侧坡度", L"小窗或分屏局部涨起时，水面往两侧平缓回落的宽度", 0.30f, 5.00f, 0.05f);
    addToggle(NavTab::Interaction, L"", SettingId::EnableBowWave, L"拖动窗口推起水浪", L"窗口浸入任务栏并左右拖动时，前方水面会微微涌起");
    addCollapsible(NavTab::Interaction, CollapsibleGroup::WindowFineTune, L"窗口响应微调");
    addFloat(NavTab::Interaction, L"", SettingId::SubmergedFullDepth, L"小窗涨满所需下沉距离", L"触发涨水后，窗口继续往下拖多远才会涨满（按任务栏高度倍数计算）", 0.50f, 1.50f, 0.05f, CollapsibleGroup::WindowFineTune);

    // 4. 系统设置
    addToggle(NavTab::System, L"常规", SettingId::AutoStart, L"开机自动启动", L"登录 Windows 时自动在后台启动");
    addToggle(NavTab::System, L"", SettingId::EnableRendering, L"启用河流渲染", L"关闭后停止颜料河渲染与取色，仅保持任务栏全透明（0% GPU 占用）");
    addSeg(NavTab::System, L"", SettingId::PerformanceMode, L"性能与帧率模式", L"", {L"流畅", L"节能", L"超级节能"});
    addAction(NavTab::System, L"配置与日志", SettingId::OpenConfig, L"配置文件", L"直接编辑 config.json，保存后立即生效", L"打开文件");
    addAction(NavTab::System, L"", SettingId::OpenLogs, L"运行日志", L"查看程序运行与排错日志所在文件夹", L"打开目录");
    addToggle(NavTab::System, L"", SettingId::EnableVerboseLogs, L"详细诊断日志", L"记录更详细的取色与窗口状态日志，仅排查问题时开启");
    addAction(NavTab::System, L"重置", SettingId::ResetAll, L"恢复默认设置", L"将所有外观、流动与交互参数还原为初始值", L"全部恢复默认");

    // 5. 关于
    addAction(NavTab::About, L"项目与更新", SettingId::OpenProjectUrl, L"项目地址", L"https://github.com/Ainscel/Tintide · 喜欢的话欢迎点个 Star", L"打开 GitHub", false, L"", true);
    addAction(NavTab::About, L"", SettingId::CheckUpdate, L"检查更新", L"", L"检查更新");
    addToggle(NavTab::About, L"", SettingId::AutoCheckUpdate, L"自动检查更新", L"后台静默检查新版本，仅检测是否有更新，不会自动执行更新");
    addSeg(NavTab::About, L"", SettingId::UpdateNotifyMode, L"新版本系统通知", L"检测到新版本时是否发送 Win11 系统通知（默认提示一次）", {L"不提示", L"提示一次", L"每次启动"});
}

void SettingsWindow::RecomputeLayout() {
    // 1. Sidebar navigation item rects (window-space DIPs)
    const float navMarginX = 10.0f;
    const float navItemH = 36.0f;
    const float navGap = 4.0f;
    float navY = 66.0f;
    for (int i = 0; i < 4; ++i) {
        navItemRects_[i] = D2D1::RectF(navMarginX, navY, kSidebarWidthDip - navMarginX, navY + navItemH);
        navY += navItemH + navGap;
    }
    // Pin "关于" cleanly at the bottom of the sidebar
    const float aboutTop = std::max(navY + 20.0f, clientHeightDip_ - 52.0f);
    navItemRects_[4] = D2D1::RectF(navMarginX, aboutTop, kSidebarWidthDip - navMarginX, aboutTop + navItemH);

    // 2. Right scrollable content layout (content-space DIPs; x is window-space DIPs)
    const float innerLeft = kSidebarWidthDip + kContentPadLeftDip;
    const float innerRight = std::max(innerLeft + 340.0f, clientWidthDip_ - kContentPadRightDip - kScrollbarReserveDip);

    float y = 14.0f;
    aboutHeroRect_ = D2D1::RectF(0, 0, 0, 0);
    if (activeTab_ == NavTab::About) {
        const float heroW = innerRight - innerLeft;
        const float bannerH = std::clamp(heroW * 0.25f, 124.0f, 168.0f);
        constexpr float kAboutMetaBarH = 38.0f;
        const float heroH = bannerH + kAboutMetaBarH;
        aboutHeroRect_ = D2D1::RectF(innerLeft, y, innerRight, y + heroH);
        y += heroH + 10.0f;
    }

    bool firstGroup = true;
    bool prevRowInSameGroup = false;

    for (RowLayout& row : rows_) {
        if (!IsRowVisible(row)) {
            row.groupHeaderRect = D2D1::RectF(0, 0, 0, 0);
            row.rowRect = D2D1::RectF(0, 0, 0, 0);
            row.controlRect = D2D1::RectF(0, 0, 0, 0);
            row.valueRect = D2D1::RectF(0, 0, 0, 0);
            row.badgeRect = D2D1::RectF(0, 0, 0, 0);
            row.resetBtnRect = D2D1::RectF(0, 0, 0, 0);
            row.showTopDivider = false;
            continue;
        }

        if (row.kind == ControlKind::CollapsibleHeader) {
            if (!firstGroup) {
                y += kGroupGapDip;
            }
            firstGroup = false;
            row.groupHeaderRect = D2D1::RectF(0, 0, 0, 0);
            row.showTopDivider = false;
            row.rowRect = D2D1::RectF(innerLeft, y, innerRight, y + kCollapsibleHeaderHDip);
            row.controlRect = row.rowRect;
            row.valueRect = D2D1::RectF(0, 0, 0, 0);
            row.resetBtnRect = D2D1::RectF(0, 0, 0, 0);
            const bool expanded = groupExpanded_[static_cast<int>(row.collapsibleGroup)];
            if (!expanded && IsGroupModified(row.collapsibleGroup)) {
                const float midY = y + kCollapsibleHeaderHDip * 0.5f;
                const float badgeW = 48.0f;
                const float badgeH = 20.0f;
                row.badgeRect = D2D1::RectF(
                    innerRight - badgeW - 6.0f,
                    midY - badgeH * 0.5f,
                    innerRight - 6.0f,
                    midY + badgeH * 0.5f
                );
            } else {
                row.badgeRect = D2D1::RectF(0, 0, 0, 0);
            }
            y += kCollapsibleHeaderHDip;
            prevRowInSameGroup = false;
            continue;
        }

        if (!row.groupTitle.empty()) {
            if (!firstGroup) {
                y += kGroupGapDip;
            }
            firstGroup = false;
            row.groupHeaderRect = D2D1::RectF(innerLeft, y, innerRight, y + kGroupHeaderHDip);
            y += kGroupHeaderHDip;
            prevRowInSameGroup = false;
        } else {
            row.groupHeaderRect = D2D1::RectF(0, 0, 0, 0);
        }

        row.showTopDivider = prevRowInSameGroup;
        prevRowInSameGroup = true;

        row.rowRect = D2D1::RectF(innerLeft, y, innerRight, y + kRowHeightDip);
        const float midY = y + kRowHeightDip * 0.5f;

        if (row.hasReset) {
            row.resetBtnRect = D2D1::RectF(
                innerRight - kResetBtnSizeDip,
                midY - kResetBtnSizeDip * 0.5f,
                innerRight,
                midY + kResetBtnSizeDip * 0.5f
            );
        } else {
            row.resetBtnRect = D2D1::RectF(0, 0, 0, 0);
        }

        const float ctrlRightEdge = row.hasReset ? (innerRight - kResetSlotWidthDip) : innerRight;
        row.valueRect = D2D1::RectF(0, 0, 0, 0);
        row.badgeRect = D2D1::RectF(0, 0, 0, 0);

        if (row.kind == ControlKind::SliderFloat || row.kind == ControlKind::SliderInt || row.kind == ControlKind::RangeSliderInt) {
            const float valWidth = (row.kind == ControlKind::RangeSliderInt) ? kRangeValueWidthDip : kValueWidthDip;
            const float valRight = ctrlRightEdge;
            const float valLeft = valRight - valWidth;
            row.valueRect = D2D1::RectF(valLeft, midY - 12.0f, valRight, midY + 12.0f);

            const float sliderRight = valLeft - 10.0f;
            const float sliderLeft = sliderRight - kSliderWidthDip;
            row.controlRect = D2D1::RectF(sliderLeft, midY - 12.0f, sliderRight, midY + 12.0f);
        } else if (row.kind == ControlKind::Toggle) {
            const float toggleW = 40.0f;
            const float toggleH = 22.0f;
            row.controlRect = D2D1::RectF(
                ctrlRightEdge - toggleW,
                midY - toggleH * 0.5f,
                ctrlRightEdge,
                midY + toggleH * 0.5f
            );
            if (!row.badgeLabel.empty()) {
                const float badgeW = 62.0f;
                const float badgeH = 22.0f;
                row.badgeRect = D2D1::RectF(
                    row.controlRect.left - 10.0f - badgeW,
                    midY - badgeH * 0.5f,
                    row.controlRect.left - 10.0f,
                    midY + badgeH * 0.5f
                );
            }
        } else if (row.kind == ControlKind::Segmented) {
            const float segW = (row.options.size() >= 4) ? 216.0f : 194.0f;
            const float segH = 30.0f;
            row.controlRect = D2D1::RectF(
                ctrlRightEdge - segW,
                midY - segH * 0.5f,
                ctrlRightEdge,
                midY + segH * 0.5f
            );
        } else if (row.kind == ControlKind::ActionButton) {
            float btnW = 92.0f;
            if (row.id == SettingId::ResetAll) {
                btnW = 108.0f;
            } else if (row.id == SettingId::OpenProjectUrl) {
                btnW = 114.0f;
            } else if (row.id == SettingId::CheckUpdate) {
                btnW = 104.0f;
            }
            const float btnH = 30.0f;
            row.controlRect = D2D1::RectF(
                ctrlRightEdge - btnW,
                midY - btnH * 0.5f,
                ctrlRightEdge,
                midY + btnH * 0.5f
            );
            const bool showUpdateBadge =
                (row.id == SettingId::CheckUpdate) &&
                updateStatus_.hasAvailableUpdate &&
                !updateStatus_.availableTagName.empty();
            if (!row.badgeLabel.empty() || showUpdateBadge) {
                const float badgeW = showUpdateBadge ? 58.0f : 62.0f;
                const float badgeH = 22.0f;
                row.badgeRect = D2D1::RectF(
                    row.controlRect.left - 10.0f - badgeW,
                    midY - badgeH * 0.5f,
                    row.controlRect.left - 10.0f,
                    midY + badgeH * 0.5f
                );
            }
        }

        y += kRowHeightDip;
    }

    y += 22.0f;
    contentHeightDip_ = y;
    const float viewportH = std::max(1.0f, clientHeightDip_ - kPageHeaderHeightDip);
    maxScrollY_ = std::max(0.0f, contentHeightDip_ - viewportH);
    ClampScroll();

    // 3. Scrollbar track & thumb
    const float sbLeft = clientWidthDip_ - 10.0f;
    const float sbRight = clientWidthDip_ - 5.0f;
    scrollbarTrackRect_ = D2D1::RectF(sbLeft, kPageHeaderHeightDip + 8.0f, sbRight, clientHeightDip_ - 8.0f);
    if (maxScrollY_ > 1.0f) {
        const float trackH = std::max(20.0f, scrollbarTrackRect_.bottom - scrollbarTrackRect_.top);
        const float thumbH = std::max(32.0f, trackH * (viewportH / contentHeightDip_));
        const float ratio = scrollY_ / maxScrollY_;
        const float thumbTop = scrollbarTrackRect_.top + ratio * (trackH - thumbH);
        scrollbarThumbRect_ = D2D1::RectF(sbLeft, thumbTop, sbRight, thumbTop + thumbH);
    } else {
        scrollbarThumbRect_ = D2D1::RectF(0, 0, 0, 0);
    }
}

void SettingsWindow::ClampScroll() noexcept {
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);
}

bool SettingsWindow::IsRowVisible(const RowLayout& row) const noexcept {
    if (row.tab != activeTab_) {
        return false;
    }
    if (row.parentGroup != CollapsibleGroup::None &&
        !groupExpanded_[static_cast<int>(row.parentGroup)]) {
        return false;
    }
    if ((row.id == SettingId::WallpaperColorPreset || row.id == SettingId::ColorPreset) &&
        config_.colorMode != "preset") {
        return false;
    }
    if (config_.colorMode == "preset" &&
        (row.id == SettingId::ColorDebounceLevel ||
         row.id == SettingId::WallpaperSampleMode ||
         row.id == SettingId::WindowSampleMode ||
         row.id == SettingId::WindowBorderStartPx)) {
        return false;
    }
    if (row.id == SettingId::ShorelineHeightRange && !config_.enableShoreline) {
        return false;
    }
    if (!config_.enableWindowDipTide &&
        (row.id == SettingId::WindowDipTriggerMode ||
         row.id == SettingId::EnableBowWave ||
         row.id == SettingId::SubmergedFullDepth ||
         row.collapsibleGroup == CollapsibleGroup::WindowFineTune)) {
        return false;
    }
    if (row.id == SettingId::TideSlopeWidth &&
        !config_.enableSnapTide && !config_.enableWindowDipTide) {
        return false;
    }
    if (row.id == SettingId::UpdateNotifyMode && !config_.autoCheckUpdate) {
        return false;
    }
    return true;
}

bool SettingsWindow::IsGroupModified(CollapsibleGroup group) const noexcept {
    if (group == CollapsibleGroup::None) {
        return false;
    }
    if (group == CollapsibleGroup::WindowFineTune && !config_.enableWindowDipTide) {
        return false;
    }
    for (const RowLayout& r : rows_) {
        if (r.parentGroup != group || !r.hasReset) {
            continue;
        }
        if (config_.colorMode == "preset" &&
            (r.id == SettingId::WindowSampleMode ||
             r.id == SettingId::WindowBorderStartPx)) {
            continue;
        }
        if (IsRowModified(r.id)) {
            return true;
        }
    }
    return false;
}

bool SettingsWindow::IsRowModified(SettingId id) const noexcept {
    const AppConfig def{};
    switch (id) {
        case SettingId::ColorMode: return config_.colorMode != def.colorMode;
        case SettingId::WallpaperColorPreset: return config_.wallpaperColorPreset != def.wallpaperColorPreset;
        case SettingId::ColorPreset: return config_.colorPreset != def.colorPreset;
        case SettingId::FlowSpeed: return !NearlyEqual(config_.flowSpeed, def.flowSpeed);
        case SettingId::Laziness: return !NearlyEqual(config_.laziness, def.laziness);
        case SettingId::WindowColorPercent: return config_.windowColorPercent != def.windowColorPercent;
        case SettingId::TideSlopeWidth: return !NearlyEqual(config_.tideSlopeWidth, def.tideSlopeWidth);
        case SettingId::StreamSharpness: return !NearlyEqual(config_.streamSharpness, def.streamSharpness);
        case SettingId::ColorDebounceLevel: return config_.colorDebounceLevel != def.colorDebounceLevel;
        case SettingId::EnableShoreline: return config_.enableShoreline != def.enableShoreline;
        case SettingId::ShorelineHeightRange:
            return config_.shorelineMinPx != def.shorelineMinPx || config_.shorelineMaxPx != def.shorelineMaxPx;
        case SettingId::EnableSnapTide: return config_.enableSnapTide != def.enableSnapTide;
        case SettingId::EnableWindowDipTide: return config_.enableWindowDipTide != def.enableWindowDipTide;
        case SettingId::WindowDipTriggerMode: return config_.windowDipTriggerMode != def.windowDipTriggerMode;
        case SettingId::EnableBowWave: return config_.enableBowWave != def.enableBowWave;
        case SettingId::TrayReadabilityMode: return config_.trayReadabilityMode != def.trayReadabilityMode;
        case SettingId::AutoStart: return autoStartEnabled_ != false;
        case SettingId::EnableRendering: return config_.enableRendering != def.enableRendering;
        case SettingId::PerformanceMode: return config_.performanceMode != def.performanceMode;
        case SettingId::EnableVerboseLogs: return config_.enableVerboseLogs != def.enableVerboseLogs;
        case SettingId::WallpaperSampleMode: return config_.wallpaperSampleMode != def.wallpaperSampleMode;
        case SettingId::WindowSampleMode: return config_.windowSampleMode != def.windowSampleMode;
        case SettingId::WindowBorderStartPx: return config_.windowBorderStartPx != def.windowBorderStartPx;
        case SettingId::SubmergedFullDepth: return !NearlyEqual(config_.submergedFullDepth, def.submergedFullDepth);
        case SettingId::WindowPigmentStartTide: return !NearlyEqual(config_.windowPigmentStartTide, def.windowPigmentStartTide);
        case SettingId::SlopeFlowFollow: return !NearlyEqual(config_.slopeFlowFollow, def.slopeFlowFollow);
        case SettingId::AutoCheckUpdate: return config_.autoCheckUpdate != def.autoCheckUpdate;
        case SettingId::UpdateNotifyMode: return config_.updateNotifyMode != def.updateNotifyMode;
        default: return false;
    }
}

bool SettingsWindow::AnySettingModified() const noexcept {
    for (const RowLayout& r : rows_) {
        if (r.hasReset && IsRowModified(r.id)) {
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

void SettingsWindow::GetRowRangeValues(SettingId id, int& outMin, int& outMax) const noexcept {
    switch (id) {
        case SettingId::ShorelineHeightRange:
            outMin = config_.shorelineMinPx;
            outMax = config_.shorelineMaxPx;
            break;
        default:
            outMin = 0;
            outMax = 0;
            break;
    }
}

int SettingsWindow::ChooseRangeThumb(const RowLayout& row, float dipX) const noexcept {
    int curMin = 0;
    int curMax = 0;
    GetRowRangeValues(row.id, curMin, curMax);
    const float trackLeft = row.controlRect.left + 7.0f;
    const float trackRight = row.controlRect.right - 7.0f;
    const float span = std::max(1.0f, trackRight - trackLeft);
    const float denom = std::max(1e-4f, row.maxVal - row.minVal);
    const float minX = trackLeft + std::clamp((static_cast<float>(curMin) - row.minVal) / denom, 0.0f, 1.0f) * span;
    const float maxX = trackLeft + std::clamp((static_cast<float>(curMax) - row.minVal) / denom, 0.0f, 1.0f) * span;
    if (curMin == curMax) {
        if (dipX < minX - 1.0f) {
            return 0;
        }
        if (dipX > maxX + 1.0f) {
            return 1;
        }
        return (curMax < static_cast<int>(std::lround(row.maxVal))) ? 1 : 0;
    }
    return (std::abs(dipX - minX) <= std::abs(dipX - maxX)) ? 0 : 1;
}

int SettingsWindow::GetRowSegmentIndex(SettingId id) const noexcept {
    switch (id) {
        case SettingId::ColorMode:
            return (config_.colorMode == "preset") ? 1 : 0;
        case SettingId::WallpaperColorPreset:
            if (config_.wallpaperColorPreset == "warm") return 1;
            if (config_.wallpaperColorPreset == "dark") return 2;
            if (config_.wallpaperColorPreset == "mint") return 3;
            return 0;
        case SettingId::ColorPreset:
            if (config_.colorPreset == "warm") return 1;
            if (config_.colorPreset == "dark") return 2;
            if (config_.colorPreset == "mint") return 3;
            return 0;
        case SettingId::WallpaperSampleMode:
            if (config_.wallpaperSampleMode == "whole") return 1;
            if (config_.wallpaperSampleMode == "focal") return 2;
            return 0;
        case SettingId::WindowSampleMode:
            return (config_.windowSampleMode == "edge") ? 1 : 0;
        case SettingId::WindowBorderStartPx:
            return (config_.windowBorderStartPx == 0) ? 0 : 1;
        case SettingId::TrayReadabilityMode:
            if (config_.trayReadabilityMode == "shadow") return 1;
            if (config_.trayReadabilityMode == "fluid") return 2;
            return 0;
        case SettingId::WindowDipTriggerMode:
            return (config_.windowDipTriggerMode == "bottom") ? 1 : 0;
        case SettingId::PerformanceMode:
            if (config_.performanceMode == "eco") return 1;
            if (config_.performanceMode == "ultra_eco") return 2;
            return 0;
        case SettingId::UpdateNotifyMode:
            if (config_.updateNotifyMode == "once") return 1;
            if (config_.updateNotifyMode == "every_launch") return 2;
            return 0;
        default:
            return 0;
    }
}

bool SettingsWindow::GetRowToggleValue(SettingId id) const noexcept {
    switch (id) {
        case SettingId::EnableShoreline: return config_.enableShoreline;
        case SettingId::EnableSnapTide: return config_.enableSnapTide;
        case SettingId::EnableWindowDipTide: return config_.enableWindowDipTide;
        case SettingId::EnableBowWave: return config_.enableBowWave;
        case SettingId::AutoStart: return autoStartEnabled_;
        case SettingId::EnableRendering: return config_.enableRendering;
        case SettingId::EnableVerboseLogs: return config_.enableVerboseLogs;
        case SettingId::AutoCheckUpdate: return config_.autoCheckUpdate;
        default: return false;
    }
}

std::wstring SettingsWindow::FormatRowValue(SettingId id) const {
    std::wostringstream oss;
    oss << std::fixed;
    switch (id) {
        case SettingId::FlowSpeed:
            oss << std::setprecision(2) << config_.flowSpeed;
            break;
        case SettingId::Laziness:
            oss << std::setprecision(2) << config_.laziness;
            break;
        case SettingId::WindowColorPercent:
            oss << config_.windowColorPercent << L"%";
            break;
        case SettingId::TideSlopeWidth:
            oss << std::setprecision(2) << config_.tideSlopeWidth;
            break;
        case SettingId::StreamSharpness:
            oss << static_cast<int>(std::lround(config_.streamSharpness * 100.0f)) << L"%";
            break;
        case SettingId::ColorDebounceLevel:
            oss << config_.colorDebounceLevel;
            break;
        case SettingId::SubmergedFullDepth:
            oss << std::setprecision(2) << config_.submergedFullDepth << L"x";
            break;
        case SettingId::WindowPigmentStartTide:
            oss << static_cast<int>(std::lround(config_.windowPigmentStartTide * 100.0f)) << L"%";
            break;
        case SettingId::SlopeFlowFollow:
            oss << static_cast<int>(std::lround(config_.slopeFlowFollow * 100.0f)) << L"%";
            break;
        case SettingId::ShorelineHeightRange:
            oss << config_.shorelineMinPx << L"~" << config_.shorelineMaxPx << L" px";
            break;
        default:
            break;
    }
    return oss.str();
}

bool SettingsWindow::ApplySliderFromDipX(int rowIndex, float dipX) {
    if (rowIndex < 0 || rowIndex >= static_cast<int>(rows_.size())) {
        return false;
    }
    const RowLayout& row = rows_[rowIndex];
    const float trackLeft = row.controlRect.left + 7.0f;
    const float trackRight = row.controlRect.right - 7.0f;
    const float span = std::max(1.0f, trackRight - trackLeft);
    const float t = std::clamp((dipX - trackLeft) / span, 0.0f, 1.0f);
    float v = row.minVal + t * (row.maxVal - row.minVal);
    if (row.stepVal > 0.0f) {
        v = std::round((v - row.minVal) / row.stepVal) * row.stepVal + row.minVal;
    }
    v = std::clamp(v, row.minVal, row.maxVal);

    bool changed = false;
    switch (row.id) {
        case SettingId::FlowSpeed:
            changed = !NearlyEqual(config_.flowSpeed, v, 0.001f);
            config_.flowSpeed = v;
            break;
        case SettingId::Laziness:
            changed = !NearlyEqual(config_.laziness, v, 0.001f);
            config_.laziness = v;
            break;
        case SettingId::WindowColorPercent: {
            const int iv = std::clamp(static_cast<int>(std::lround(v)), 10, 75);
            changed = (config_.windowColorPercent != iv);
            config_.windowColorPercent = iv;
            break;
        }
        case SettingId::TideSlopeWidth:
            changed = !NearlyEqual(config_.tideSlopeWidth, v, 0.001f);
            config_.tideSlopeWidth = v;
            break;
        case SettingId::StreamSharpness:
            changed = !NearlyEqual(config_.streamSharpness, v, 0.001f);
            config_.streamSharpness = v;
            break;
        case SettingId::ColorDebounceLevel: {
            const int iv = std::clamp(static_cast<int>(std::lround(v)), 0, 10);
            changed = (config_.colorDebounceLevel != iv);
            config_.colorDebounceLevel = iv;
            break;
        }
        case SettingId::SubmergedFullDepth:
            changed = !NearlyEqual(config_.submergedFullDepth, v, 0.001f);
            config_.submergedFullDepth = v;
            break;
        case SettingId::WindowPigmentStartTide:
            changed = !NearlyEqual(config_.windowPigmentStartTide, v, 0.001f);
            config_.windowPigmentStartTide = v;
            break;
        case SettingId::SlopeFlowFollow:
            changed = !NearlyEqual(config_.slopeFlowFollow, v, 0.001f);
            config_.slopeFlowFollow = v;
            break;
        case SettingId::ShorelineHeightRange: {
            const int minBound = static_cast<int>(std::lround(row.minVal));
            const int maxBound = static_cast<int>(std::lround(row.maxVal));
            const int iv = std::clamp(static_cast<int>(std::lround(v)), minBound, maxBound);
            if (draggingRangeThumb_ == 0) {
                const int nextMin = std::min(iv, config_.shorelineMaxPx);
                changed = (config_.shorelineMinPx != nextMin);
                config_.shorelineMinPx = nextMin;
            } else {
                const int nextMax = std::max(iv, config_.shorelineMinPx);
                changed = (config_.shorelineMaxPx != nextMax);
                config_.shorelineMaxPx = nextMax;
            }
            break;
        }
        default:
            return false;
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
    if (segmentIndex >= static_cast<int>(row.options.size())) {
        return;
    }

    bool changed = false;
    switch (row.id) {
        case SettingId::ColorMode: {
            const std::string target = (segmentIndex == 1) ? "preset" : "live";
            changed = (config_.colorMode != target);
            config_.colorMode = target;
            break;
        }
        case SettingId::WallpaperColorPreset: {
            static constexpr const char* kWpPresets[4] = {"blue", "warm", "dark", "mint"};
            const std::string target = kWpPresets[std::clamp(segmentIndex, 0, 3)];
            changed = (config_.wallpaperColorPreset != target);
            config_.wallpaperColorPreset = target;
            break;
        }
        case SettingId::ColorPreset: {
            static constexpr const char* kPresets[4] = {"white", "warm", "dark", "mint"};
            const std::string target = kPresets[std::clamp(segmentIndex, 0, 3)];
            changed = (config_.colorPreset != target);
            config_.colorPreset = target;
            break;
        }
        case SettingId::WallpaperSampleMode: {
            static constexpr const char* kModes[3] = {"taskbar", "whole", "focal"};
            const std::string target = kModes[std::clamp(segmentIndex, 0, 2)];
            changed = (config_.wallpaperSampleMode != target);
            config_.wallpaperSampleMode = target;
            break;
        }
        case SettingId::WindowSampleMode: {
            const std::string target = (segmentIndex == 1) ? "edge" : "hybrid";
            changed = (config_.windowSampleMode != target);
            config_.windowSampleMode = target;
            break;
        }
        case SettingId::WindowBorderStartPx: {
            const int target = (segmentIndex == 0) ? 0 : 1;
            changed = (config_.windowBorderStartPx != target);
            config_.windowBorderStartPx = target;
            break;
        }
        case SettingId::TrayReadabilityMode: {
            static constexpr const char* kModes[3] = {"off", "shadow", "fluid"};
            const std::string target = kModes[std::clamp(segmentIndex, 0, 2)];
            changed = (config_.trayReadabilityMode != target);
            config_.trayReadabilityMode = target;
            break;
        }
        case SettingId::WindowDipTriggerMode: {
            const std::string target = (segmentIndex == 1) ? "bottom" : "top";
            changed = (config_.windowDipTriggerMode != target);
            config_.windowDipTriggerMode = target;
            break;
        }
        case SettingId::PerformanceMode: {
            static constexpr const char* kPerfModes[3] = {"smooth", "eco", "ultra_eco"};
            const std::string target = kPerfModes[std::clamp(segmentIndex, 0, 2)];
            changed = (config_.performanceMode != target);
            config_.performanceMode = target;
            break;
        }
        case SettingId::UpdateNotifyMode: {
            static constexpr const char* kNotifyModes[3] = {"off", "once", "every_launch"};
            const std::string target = kNotifyModes[std::clamp(segmentIndex, 0, 2)];
            changed = (config_.updateNotifyMode != target);
            config_.updateNotifyMode = target;
            break;
        }
        default:
            return;
    }

    if (changed) {
        if (row.id == SettingId::ColorMode) {
            RecomputeLayout();
        }
        NotifyPreviewAndScheduleSave(true);
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void SettingsWindow::ApplyToggleClick(int rowIndex) {
    if (rowIndex < 0 || rowIndex >= static_cast<int>(rows_.size())) {
        return;
    }
    const RowLayout& row = rows_[rowIndex];
    if (row.isPlaceholder) {
        return;
    }

    if (row.id == SettingId::AutoStart) {
        const bool next = !autoStartEnabled_;
        if (callbacks_.onSetAutoStart && callbacks_.onSetAutoStart(next)) {
            autoStartEnabled_ = next;
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    switch (row.id) {
        case SettingId::EnableShoreline:
            config_.enableShoreline = !config_.enableShoreline;
            RecomputeLayout();
            break;
        case SettingId::EnableSnapTide:
            config_.enableSnapTide = !config_.enableSnapTide;
            RecomputeLayout();
            break;
        case SettingId::EnableWindowDipTide:
            config_.enableWindowDipTide = !config_.enableWindowDipTide;
            RecomputeLayout();
            break;
        case SettingId::EnableBowWave:
            config_.enableBowWave = !config_.enableBowWave;
            break;
        case SettingId::EnableRendering:
            config_.enableRendering = !config_.enableRendering;
            break;
        case SettingId::EnableVerboseLogs:
            config_.enableVerboseLogs = !config_.enableVerboseLogs;
            break;
        case SettingId::AutoCheckUpdate:
            config_.autoCheckUpdate = !config_.autoCheckUpdate;
            RecomputeLayout();
            break;
        default:
            return;
    }
    NotifyPreviewAndScheduleSave(true);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::TriggerActionClick(SettingId id) {
    switch (id) {
        case SettingId::OpenConfig:
            if (callbacks_.onOpenConfigFile) {
                callbacks_.onOpenConfigFile();
            }
            break;
        case SettingId::OpenLogs:
            if (callbacks_.onOpenLogDir) {
                callbacks_.onOpenLogDir();
            }
            break;
        case SettingId::ResetAll:
            if (AnySettingModified()) {
                ResetAllSettings();
            }
            break;
        case SettingId::OpenProjectUrl:
            if (callbacks_.onOpenProjectUrl) {
                callbacks_.onOpenProjectUrl();
            }
            break;
        case SettingId::CheckUpdate:
            if (IsUpdateActionDisabled(updateStatus_)) {
                break;
            }
            if (updateStatus_.phase == UpdatePhase::UpdateAvailable ||
                (updateStatus_.phase == UpdatePhase::Failed && updateStatus_.hasAvailableUpdate)) {
                if (callbacks_.onDownloadAndInstallUpdate) {
                    callbacks_.onDownloadAndInstallUpdate();
                }
            } else if (updateStatus_.phase == UpdatePhase::ReadyToInstall) {
                if (callbacks_.onInstallReadyUpdate) {
                    callbacks_.onInstallReadyUpdate();
                }
            } else {
                if (callbacks_.onCheckUpdate) {
                    callbacks_.onCheckUpdate();
                }
            }
            break;
        default:
            break;
    }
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
        case SettingId::WallpaperColorPreset: config_.wallpaperColorPreset = def.wallpaperColorPreset; break;
        case SettingId::ColorPreset: config_.colorPreset = def.colorPreset; break;
        case SettingId::FlowSpeed: config_.flowSpeed = def.flowSpeed; break;
        case SettingId::Laziness: config_.laziness = def.laziness; break;
        case SettingId::WindowColorPercent: config_.windowColorPercent = def.windowColorPercent; break;
        case SettingId::TideSlopeWidth: config_.tideSlopeWidth = def.tideSlopeWidth; break;
        case SettingId::StreamSharpness: config_.streamSharpness = def.streamSharpness; break;
        case SettingId::ColorDebounceLevel: config_.colorDebounceLevel = def.colorDebounceLevel; break;
        case SettingId::EnableShoreline: config_.enableShoreline = def.enableShoreline; break;
        case SettingId::ShorelineHeightRange:
            config_.shorelineMinPx = def.shorelineMinPx;
            config_.shorelineMaxPx = def.shorelineMaxPx;
            break;
        case SettingId::EnableSnapTide: config_.enableSnapTide = def.enableSnapTide; break;
        case SettingId::EnableWindowDipTide: config_.enableWindowDipTide = def.enableWindowDipTide; break;
        case SettingId::WindowDipTriggerMode: config_.windowDipTriggerMode = def.windowDipTriggerMode; break;
        case SettingId::EnableBowWave: config_.enableBowWave = def.enableBowWave; break;
        case SettingId::TrayReadabilityMode: config_.trayReadabilityMode = def.trayReadabilityMode; break;
        case SettingId::WallpaperSampleMode: config_.wallpaperSampleMode = def.wallpaperSampleMode; break;
        case SettingId::WindowSampleMode: config_.windowSampleMode = def.windowSampleMode; break;
        case SettingId::WindowBorderStartPx: config_.windowBorderStartPx = def.windowBorderStartPx; break;
        case SettingId::SubmergedFullDepth: config_.submergedFullDepth = def.submergedFullDepth; break;
        case SettingId::WindowPigmentStartTide: config_.windowPigmentStartTide = def.windowPigmentStartTide; break;
        case SettingId::SlopeFlowFollow: config_.slopeFlowFollow = def.slopeFlowFollow; break;
        case SettingId::EnableRendering: config_.enableRendering = def.enableRendering; break;
        case SettingId::PerformanceMode: config_.performanceMode = def.performanceMode; break;
        case SettingId::EnableVerboseLogs: config_.enableVerboseLogs = def.enableVerboseLogs; break;
        case SettingId::AutoCheckUpdate: config_.autoCheckUpdate = def.autoCheckUpdate; break;
        case SettingId::UpdateNotifyMode: config_.updateNotifyMode = def.updateNotifyMode; break;
        default: break;
    }
    if (id == SettingId::ColorMode ||
        id == SettingId::EnableShoreline ||
        id == SettingId::EnableSnapTide ||
        id == SettingId::EnableWindowDipTide ||
        id == SettingId::AutoCheckUpdate) {
        RecomputeLayout();
    }
    NotifyPreviewAndScheduleSave(true);
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::ResetAllSettings() {
    const std::string preservedNotifiedTag = config_.lastNotifiedUpdateTag;
    config_ = AppConfig{};
    config_.lastNotifiedUpdateTag = preservedNotifiedTag;
    if (autoStartEnabled_ && callbacks_.onSetAutoStart) {
        if (callbacks_.onSetAutoStart(false)) {
            autoStartEnabled_ = false;
        }
    }
    RecomputeLayout();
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
    // 1. Left navigation sidebar
    if (dipX < kSidebarWidthDip) {
        for (int i = 0; i < 5; ++i) {
            if (PointInRect(dipX, dipY, navItemRects_[i])) {
                return {HitZone::NavItem, i, -1};
            }
        }
        return {};
    }

    // 2. Scrollbar thumb
    if (maxScrollY_ > 1.0f && PointInRect(dipX, dipY, scrollbarThumbRect_)) {
        return {HitZone::ScrollbarThumb, -1, -1};
    }

    // 3. Scrollable content area
    if (dipY < kPageHeaderHeightDip) {
        return {};
    }
    const float contentY = dipY - kPageHeaderHeightDip + scrollY_;

    for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
        const RowLayout& row = rows_[i];
        if (!IsRowVisible(row)) {
            continue;
        }
        if (row.hasReset && IsRowModified(row.id) && PointInRect(dipX, contentY, row.resetBtnRect)) {
            return {HitZone::RowReset, i, -1};
        }
        if (!row.isPlaceholder && PointInRect(dipX, contentY, row.controlRect)) {
            if (row.id == SettingId::ResetAll && !AnySettingModified()) {
                return {};
            }
            if (row.id == SettingId::CheckUpdate && IsUpdateActionDisabled(updateStatus_)) {
                return {};
            }
            int segIdx = -1;
            if (row.kind == ControlKind::Segmented && !row.options.empty()) {
                const float w = row.controlRect.right - row.controlRect.left;
                const float rel = std::clamp((dipX - row.controlRect.left) / std::max(1.0f, w), 0.0f, 0.9999f);
                segIdx = static_cast<int>(rel * static_cast<float>(row.options.size()));
            } else if (row.kind == ControlKind::RangeSliderInt) {
                segIdx = ChooseRangeThumb(row, dipX);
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

    if (!makeFmt(brandTitleFormat_, DWRITE_FONT_WEIGHT_SEMI_BOLD, 15.5f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(pageTitleFormat_, DWRITE_FONT_WEIGHT_SEMI_BOLD, 18.0f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(navFormat_, DWRITE_FONT_WEIGHT_NORMAL, 13.0f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(navActiveFormat_, DWRITE_FONT_WEIGHT_SEMI_BOLD, 13.0f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(groupFormat_, DWRITE_FONT_WEIGHT_SEMI_BOLD, 12.0f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(labelFormat_, DWRITE_FONT_WEIGHT_MEDIUM, 13.0f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(subFormat_, DWRITE_FONT_WEIGHT_NORMAL, 11.5f, DWRITE_TEXT_ALIGNMENT_LEADING) ||
        !makeFmt(valueFormat_, DWRITE_FONT_WEIGHT_MEDIUM, 12.0f, DWRITE_TEXT_ALIGNMENT_TRAILING) ||
        !makeFmt(centerSmallFormat_, DWRITE_FONT_WEIGHT_NORMAL, 11.5f, DWRITE_TEXT_ALIGNMENT_CENTER) ||
        !makeFmt(centerMediumFormat_, DWRITE_FONT_WEIGHT_MEDIUM, 12.0f, DWRITE_TEXT_ALIGNMENT_CENTER)) {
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

    if (!brandLogoBitmap_ && !brandLogoLoadAttempted_) {
        brandLogoLoadAttempted_ = true;
        brandLogoBitmap_ = LoadBrandLogoBitmap(renderTarget_.Get());
    }
    if (!aboutBannerBitmap_ && !aboutBannerLoadAttempted_) {
        aboutBannerLoadAttempted_ = true;
        aboutBannerBitmap_ = LoadAboutBannerBitmap(renderTarget_.Get());
    }
    return true;
}

void SettingsWindow::DiscardGraphicsResources() {
    aboutBannerBitmap_.Reset();
    aboutBannerLoadAttempted_ = false;
    brandLogoBitmap_.Reset();
    brandLogoLoadAttempted_ = false;
    renderTarget_.Reset();
    brandTitleFormat_.Reset();
    pageTitleFormat_.Reset();
    navFormat_.Reset();
    navActiveFormat_.Reset();
    groupFormat_.Reset();
    labelFormat_.Reset();
    subFormat_.Reset();
    valueFormat_.Reset();
    centerSmallFormat_.Reset();
    centerMediumFormat_.Reset();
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
    renderTarget_->Clear(pal.contentBg);

    // -------------------------------------------------------------------------
    // 1. Left Sidebar (soft neutral gray #F7F8FA + 1px hairline separator)
    // -------------------------------------------------------------------------
    brush->SetColor(pal.sidebarBg);
    renderTarget_->FillRectangle(D2D1::RectF(0.0f, 0.0f, kSidebarWidthDip, clientHeightDip_), brush.Get());

    // Brand mark & version at top-left
    if (brandLogoBitmap_) {
        renderTarget_->DrawBitmap(
            brandLogoBitmap_.Get(),
            D2D1::RectF(18.0f, 18.0f, 46.0f, 46.0f),
            1.0f,
            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR
        );
    } else {
        ui::DrawBrandWaveMark(renderTarget_.Get(), d2dFactory_.Get(), brush.Get(), 18.0f, 18.0f, 28.0f);
    }
    brush->SetColor(pal.textPrimary);
    const wchar_t* brandName = L"Tintide";
    renderTarget_->DrawTextW(
        brandName,
        static_cast<UINT32>(::wcslen(brandName)),
        brandTitleFormat_.Get(),
        D2D1::RectF(54.0f, 16.0f, 130.0f, 36.0f),
        brush.Get()
    );
    brush->SetColor(pal.textMuted);
    renderTarget_->DrawTextW(
        kAppVersionLabel,
        static_cast<UINT32>(::wcslen(kAppVersionLabel)),
        subFormat_.Get(),
        D2D1::RectF(54.0f, 33.0f, 140.0f, 49.0f),
        brush.Get()
    );

    // Subtle hairline above pinned "关于" item
    const float aboutDividerY = navItemRects_[4].top - 10.0f;
    brush->SetColor(pal.divider);
    renderTarget_->DrawLine(
        D2D1::Point2F(16.0f, aboutDividerY),
        D2D1::Point2F(kSidebarWidthDip - 16.0f, aboutDividerY),
        brush.Get(),
        1.0f
    );

    // Navigation items
    for (int i = 0; i < 5; ++i) {
        const D2D1_RECT_F& nr = navItemRects_[i];
        const bool isActive = (static_cast<int>(activeTab_) == i);
        const bool isHovered = (hovered_.zone == HitZone::NavItem && hovered_.index == i);

        if (isActive) {
            brush->SetColor(pal.navSelected);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(nr, 6.0f, 6.0f), brush.Get());
            // Restrained 3px cobalt-blue left indicator pill
            brush->SetColor(pal.accent);
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(nr.left + 1.5f, nr.top + 9.0f, nr.left + 4.5f, nr.bottom - 9.0f), 1.5f, 1.5f),
                brush.Get()
            );
        } else if (isHovered) {
            brush->SetColor(pal.navHover);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(nr, 6.0f, 6.0f), brush.Get());
        }

        const float iconCx = nr.left + 21.0f;
        const float iconCy = (nr.top + nr.bottom) * 0.5f;
        brush->SetColor(isActive ? pal.accent : pal.textSecondary);
        switch (i) {
            case 0: ui::DrawAppearanceIcon(renderTarget_.Get(), d2dFactory_.Get(), brush.Get(), iconCx, iconCy, 6.2f); break;
            case 1: ui::DrawInteractIcon(renderTarget_.Get(), d2dFactory_.Get(), brush.Get(), iconCx, iconCy, 6.0f); break;
            case 2: ui::DrawResponseIcon(renderTarget_.Get(), d2dFactory_.Get(), brush.Get(), iconCx, iconCy, 6.0f); break;
            case 3: ui::DrawSystemIcon(renderTarget_.Get(), brush.Get(), iconCx, iconCy, 5.8f); break;
            case 4: ui::DrawAboutIcon(renderTarget_.Get(), brush.Get(), iconCx, iconCy, 6.0f); break;
            default: break;
        }

        brush->SetColor(isActive ? pal.textPrimary : pal.textSecondary);
        const wchar_t* label = GetNavLabel(i);
        renderTarget_->DrawTextW(
            label,
            static_cast<UINT32>(::wcslen(label)),
            isActive ? navActiveFormat_.Get() : navFormat_.Get(),
            D2D1::RectF(nr.left + 38.0f, nr.top, nr.right - 22.0f, nr.bottom),
            brush.Get()
        );
        if (i == 4 && updateStatus_.hasAvailableUpdate) {
            brush->SetColor(pal.accent);
            renderTarget_->FillEllipse(
                D2D1::Ellipse(D2D1::Point2F(nr.right - 14.0f, iconCy), 3.2f, 3.2f),
                brush.Get()
            );
        }
    }

    // Crisp 1px vertical separator between sidebar and content
    brush->SetColor(pal.divider);
    renderTarget_->DrawLine(
        D2D1::Point2F(kSidebarWidthDip - 0.5f, 0.0f),
        D2D1::Point2F(kSidebarWidthDip - 0.5f, clientHeightDip_),
        brush.Get(),
        1.0f
    );

    // -------------------------------------------------------------------------
    // 2. Right Content Header (pure white flat header + subtle 1px hairline)
    // -------------------------------------------------------------------------
    const float headerLeft = kSidebarWidthDip + kContentPadLeftDip;
    const float headerRight = clientWidthDip_ - kContentPadRightDip;
    const int tabIdx = static_cast<int>(activeTab_);

    brush->SetColor(pal.textPrimary);
    const wchar_t* pageTitle = GetNavLabel(tabIdx);
    renderTarget_->DrawTextW(
        pageTitle,
        static_cast<UINT32>(::wcslen(pageTitle)),
        pageTitleFormat_.Get(),
        D2D1::RectF(headerLeft, 15.0f, headerRight, 40.0f),
        brush.Get()
    );

    brush->SetColor(pal.textSecondary);
    const wchar_t* pageSub = GetTabSubtitle(tabIdx);
    renderTarget_->DrawTextW(
        pageSub,
        static_cast<UINT32>(::wcslen(pageSub)),
        subFormat_.Get(),
        D2D1::RectF(headerLeft, 41.0f, headerRight, 59.0f),
        brush.Get()
    );

    brush->SetColor(pal.rowDivider);
    renderTarget_->DrawLine(
        D2D1::Point2F(kSidebarWidthDip, kPageHeaderHeightDip - 0.5f),
        D2D1::Point2F(clientWidthDip_, kPageHeaderHeightDip - 0.5f),
        brush.Get(),
        1.0f
    );

    // -------------------------------------------------------------------------
    // 3. Scrollable Flat Content Body
    // -------------------------------------------------------------------------
    const D2D1_RECT_F clipRect = D2D1::RectF(kSidebarWidthDip, kPageHeaderHeightDip, clientWidthDip_, clientHeightDip_);
    renderTarget_->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_ALIASED);
    renderTarget_->SetTransform(D2D1::Matrix3x2F::Translation(0.0f, kPageHeaderHeightDip - scrollY_));

    // About Hero Block (wide rounded brand banner + compact tagline/version bar)
    if (activeTab_ == NavTab::About) {
        const D2D1_RECT_F& hr = aboutHeroRect_;
        constexpr float kAboutMetaBarH = 38.0f;
        const wchar_t* tagline = L"面向Windows11的轻量任务栏颜色流动视效工具";

        if (aboutBannerBitmap_) {
            const D2D1_RECT_F bannerRect = D2D1::RectF(hr.left, hr.top, hr.right, hr.bottom - kAboutMetaBarH);
            const float dstW = std::max(1.0f, bannerRect.right - bannerRect.left);
            const float dstH = std::max(1.0f, bannerRect.bottom - bannerRect.top);
            const D2D1_SIZE_F bmpSize = aboutBannerBitmap_->GetSize();
            const float srcAspect = (bmpSize.height > 0.0f) ? (bmpSize.width / bmpSize.height) : 2.0f;
            const float dstAspect = dstW / dstH;

            D2D1_RECT_F srcRect = D2D1::RectF(0.0f, 0.0f, bmpSize.width, bmpSize.height);
            if (dstAspect > srcAspect) {
                const float cropH = bmpSize.width / dstAspect;
                const float cropTop = (bmpSize.height - cropH) * 0.5f;
                srcRect = D2D1::RectF(0.0f, cropTop, bmpSize.width, cropTop + cropH);
            } else {
                const float cropW = bmpSize.height * dstAspect;
                const float cropLeft = (bmpSize.width - cropW) * 0.5f;
                srcRect = D2D1::RectF(cropLeft, 0.0f, cropLeft + cropW, bmpSize.height);
            }

            constexpr float kBannerRadius = 10.0f;
            const D2D1_ROUNDED_RECT roundedBanner = D2D1::RoundedRect(bannerRect, kBannerRadius, kBannerRadius);
            Microsoft::WRL::ComPtr<ID2D1RoundedRectangleGeometry> clipGeo;
            if (SUCCEEDED(d2dFactory_->CreateRoundedRectangleGeometry(roundedBanner, clipGeo.GetAddressOf())) && clipGeo) {
                renderTarget_->PushLayer(
                    D2D1::LayerParameters(bannerRect, clipGeo.Get()),
                    nullptr
                );
                renderTarget_->DrawBitmap(
                    aboutBannerBitmap_.Get(),
                    bannerRect,
                    1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                    &srcRect
                );
                renderTarget_->PopLayer();
            } else {
                renderTarget_->DrawBitmap(
                    aboutBannerBitmap_.Get(),
                    bannerRect,
                    1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                    &srcRect
                );
            }

            // Subtle 1px inner border for crisp edge separation on pure white canvas
            brush->SetColor(ui::Rgba(0, 0, 0, 0.06f));
            renderTarget_->DrawRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(bannerRect.left + 0.5f, bannerRect.top + 0.5f, bannerRect.right - 0.5f, bannerRect.bottom - 0.5f),
                    kBannerRadius,
                    kBannerRadius
                ),
                brush.Get(),
                1.0f
            );

            // Compact metadata bar below the banner: tagline on left, version pill on right
            const float metaTop = bannerRect.bottom + 8.0f;
            const float metaBottom = hr.bottom - 8.0f;
            const float pillW = 54.0f;
            const float pillH = 20.0f;
            const float pillTop = metaTop + (metaBottom - metaTop - pillH) * 0.5f;
            const D2D1_RECT_F verPill = D2D1::RectF(hr.right - pillW, pillTop, hr.right, pillTop + pillH);

            brush->SetColor(pal.textSecondary);
            renderTarget_->DrawTextW(
                tagline,
                static_cast<UINT32>(::wcslen(tagline)),
                subFormat_.Get(),
                D2D1::RectF(hr.left, metaTop, verPill.left - 12.0f, metaBottom),
                brush.Get()
            );

            brush->SetColor(pal.badgeBg);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(verPill, 10.0f, 10.0f), brush.Get());
            brush->SetColor(pal.textSecondary);
            renderTarget_->DrawTextW(
                kAppVersionLabel,
                static_cast<UINT32>(::wcslen(kAppVersionLabel)),
                centerSmallFormat_.Get(),
                verPill,
                brush.Get()
            );
        } else {
            if (brandLogoBitmap_) {
                renderTarget_->DrawBitmap(
                    brandLogoBitmap_.Get(),
                    D2D1::RectF(hr.left, hr.top + 12.0f, hr.left + 46.0f, hr.top + 58.0f),
                    1.0f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR
                );
            } else {
                ui::DrawBrandWaveMark(renderTarget_.Get(), d2dFactory_.Get(), brush.Get(), hr.left, hr.top + 12.0f, 46.0f);
            }

            const float textX = hr.left + 60.0f;
            brush->SetColor(pal.textPrimary);
            renderTarget_->DrawTextW(
                brandName,
                static_cast<UINT32>(::wcslen(brandName)),
                pageTitleFormat_.Get(),
                D2D1::RectF(textX, hr.top + 12.0f, textX + 80.0f, hr.top + 38.0f),
                brush.Get()
            );

            const D2D1_RECT_F verPill = D2D1::RectF(textX + 74.0f, hr.top + 16.0f, textX + 124.0f, hr.top + 35.0f);
            brush->SetColor(pal.badgeBg);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(verPill, 9.5f, 9.5f), brush.Get());
            brush->SetColor(pal.textSecondary);
            renderTarget_->DrawTextW(
                kAppVersionLabel,
                static_cast<UINT32>(::wcslen(kAppVersionLabel)),
                centerSmallFormat_.Get(),
                verPill,
                brush.Get()
            );

            brush->SetColor(pal.textSecondary);
            renderTarget_->DrawTextW(
                tagline,
                static_cast<UINT32>(::wcslen(tagline)),
                subFormat_.Get(),
                D2D1::RectF(textX, hr.top + 39.0f, hr.right, hr.top + 59.0f),
                brush.Get()
            );
        }

        brush->SetColor(pal.rowDivider);
        renderTarget_->DrawLine(
            D2D1::Point2F(hr.left, hr.bottom),
            D2D1::Point2F(hr.right, hr.bottom),
            brush.Get(),
            1.0f
        );
    }

    // Draw rows for active tab
    for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
        const RowLayout& row = rows_[i];
        if (!IsRowVisible(row)) {
            continue;
        }

        if (row.kind == ControlKind::CollapsibleHeader) {
            const bool expanded = groupExpanded_[static_cast<int>(row.collapsibleGroup)];
            const bool isHot = (hovered_.zone == HitZone::RowControl && hovered_.index == i);
            const D2D1_RECT_F bgRect = D2D1::RectF(
                row.rowRect.left - 6.0f,
                row.rowRect.top + 2.0f,
                row.rowRect.right + 6.0f,
                row.rowRect.bottom - 2.0f
            );
            if (isHot) {
                brush->SetColor(pal.itemHover);
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(bgRect, 6.0f, 6.0f), brush.Get());
            }

            const float midY = (row.rowRect.top + row.rowRect.bottom) * 0.5f;
            brush->SetColor((expanded || isHot) ? pal.textPrimary : pal.textSecondary);
            ui::DrawChevronIcon(
                renderTarget_.Get(),
                brush.Get(),
                row.rowRect.left + 6.0f,
                midY,
                3.6f,
                expanded
            );
            renderTarget_->DrawTextW(
                row.title.c_str(),
                static_cast<UINT32>(row.title.size()),
                groupFormat_.Get(),
                D2D1::RectF(row.rowRect.left + 18.0f, row.rowRect.top, row.rowRect.right - 60.0f, row.rowRect.bottom),
                brush.Get()
            );

            if (!expanded && row.badgeRect.right > row.badgeRect.left) {
                brush->SetColor(pal.badgeBg);
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.badgeRect, 10.0f, 10.0f), brush.Get());
                brush->SetColor(pal.textSecondary);
                const wchar_t* modLabel = L"已调整";
                renderTarget_->DrawTextW(
                    modLabel,
                    static_cast<UINT32>(::wcslen(modLabel)),
                    centerSmallFormat_.Get(),
                    row.badgeRect,
                    brush.Get()
                );
            }
            continue;
        }

        // Section Group Header
        if (!row.groupTitle.empty()) {
            brush->SetColor(pal.textSecondary);
            renderTarget_->DrawTextW(
                row.groupTitle.c_str(),
                static_cast<UINT32>(row.groupTitle.size()),
                groupFormat_.Get(),
                row.groupHeaderRect,
                brush.Get()
            );
        }

        // Whisper-light 1px intra-group hairline divider
        if (row.showTopDivider) {
            brush->SetColor(pal.rowDivider);
            renderTarget_->DrawLine(
                D2D1::Point2F(row.rowRect.left, row.rowRect.top + 0.5f),
                D2D1::Point2F(row.rowRect.right, row.rowRect.top + 0.5f),
                brush.Get(),
                1.0f
            );
        }

        const bool dimmedResetAll = (row.id == SettingId::ResetAll && !AnySettingModified());
        const bool isUpdateRow = (row.id == SettingId::CheckUpdate);
        const bool isPerfRow = (row.id == SettingId::PerformanceMode);
        const bool isWpSampleRow = (row.id == SettingId::WallpaperSampleMode);
        const bool mutedRow = row.isPlaceholder;

        const std::wstring effectiveSubtitle = isUpdateRow
            ? FormatUpdateSubtitle(updateStatus_)
            : (isPerfRow
                ? FormatPerformanceModeSubtitle(config_.performanceMode)
                : (isWpSampleRow
                    ? FormatWallpaperSampleModeSubtitle(config_.wallpaperSampleMode)
                    : row.subtitle));
        const std::wstring effectiveBadge = (isUpdateRow && updateStatus_.hasAvailableUpdate && !updateStatus_.availableTagName.empty())
            ? Logger::Utf8ToWide(updateStatus_.availableTagName)
            : row.badgeLabel;

        // Compute left text right-bound cleanly before badge / control
        float textRight = row.controlRect.left - 16.0f;
        if (!effectiveBadge.empty()) {
            textRight = std::min(textRight, row.badgeRect.left - 12.0f);
        }

        brush->SetColor(mutedRow ? pal.textMuted : pal.textPrimary);
        renderTarget_->DrawTextW(
            row.title.c_str(),
            static_cast<UINT32>(row.title.size()),
            labelFormat_.Get(),
            D2D1::RectF(row.rowRect.left, row.rowRect.top + 9.0f, textRight, row.rowRect.top + 31.0f),
            brush.Get()
        );
        if (!effectiveSubtitle.empty()) {
            const bool isUpdateError = isUpdateRow && updateStatus_.phase == UpdatePhase::Failed;
            brush->SetColor(row.isPlaceholder ? pal.textMuted : (isUpdateError ? pal.dangerText : pal.textSecondary));
            renderTarget_->DrawTextW(
                effectiveSubtitle.c_str(),
                static_cast<UINT32>(effectiveSubtitle.size()),
                subFormat_.Get(),
                D2D1::RectF(row.rowRect.left, row.rowRect.top + 30.0f, textRight, row.rowRect.bottom - 8.0f),
                brush.Get()
            );
        }

        // Optional status / version badge pill
        if (!effectiveBadge.empty()) {
            const bool isAccentBadge = isUpdateRow && updateStatus_.hasAvailableUpdate;
            brush->SetColor(isAccentBadge ? ui::Rgba(239, 246, 255) : pal.badgeBg);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.badgeRect, 11.0f, 11.0f), brush.Get());
            brush->SetColor(isAccentBadge ? pal.accent : pal.textMuted);
            renderTarget_->DrawTextW(
                effectiveBadge.c_str(),
                static_cast<UINT32>(effectiveBadge.size()),
                centerSmallFormat_.Get(),
                row.badgeRect,
                brush.Get()
            );
        }

        // Right-side control rendering
        if (row.kind == ControlKind::SliderFloat || row.kind == ControlKind::SliderInt) {
            const float val = GetRowNumericValue(row.id);
            const float ratio = std::clamp((val - row.minVal) / std::max(1e-4f, row.maxVal - row.minVal), 0.0f, 1.0f);
            const float trackLeft = row.controlRect.left + 7.0f;
            const float trackRight = row.controlRect.right - 7.0f;
            const float cy = (row.controlRect.top + row.controlRect.bottom) * 0.5f;
            const float thumbX = trackLeft + ratio * (trackRight - trackLeft);

            brush->SetColor(pal.trackBg);
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(trackLeft, cy - 2.0f, trackRight, cy + 2.0f), 2.0f, 2.0f),
                brush.Get()
            );
            brush->SetColor(pal.accent);
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(trackLeft, cy - 2.0f, thumbX, cy + 2.0f), 2.0f, 2.0f),
                brush.Get()
            );

            const bool thumbHot = (draggingSliderRow_ == i) || (hovered_.zone == HitZone::RowControl && hovered_.index == i);
            const float r = thumbHot ? 7.0f : 6.0f;
            brush->SetColor(pal.contentBg);
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), r, r), brush.Get());
            brush->SetColor(thumbHot ? pal.accentHover : pal.accent);
            renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), r, r), brush.Get(), 2.0f);

            const std::wstring valStr = FormatRowValue(row.id);
            brush->SetColor(pal.textPrimary);
            renderTarget_->DrawTextW(
                valStr.c_str(),
                static_cast<UINT32>(valStr.size()),
                valueFormat_.Get(),
                row.valueRect,
                brush.Get()
            );
        } else if (row.kind == ControlKind::RangeSliderInt) {
            int curMin = 0;
            int curMax = 0;
            GetRowRangeValues(row.id, curMin, curMax);
            const float denom = std::max(1e-4f, row.maxVal - row.minVal);
            const float minRatio = std::clamp((static_cast<float>(curMin) - row.minVal) / denom, 0.0f, 1.0f);
            const float maxRatio = std::clamp((static_cast<float>(curMax) - row.minVal) / denom, 0.0f, 1.0f);
            const float trackLeft = row.controlRect.left + 7.0f;
            const float trackRight = row.controlRect.right - 7.0f;
            const float cy = (row.controlRect.top + row.controlRect.bottom) * 0.5f;
            const float minThumbX = trackLeft + minRatio * (trackRight - trackLeft);
            const float maxThumbX = trackLeft + maxRatio * (trackRight - trackLeft);

            brush->SetColor(pal.trackBg);
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(trackLeft, cy - 2.0f, trackRight, cy + 2.0f), 2.0f, 2.0f),
                brush.Get()
            );
            if (maxThumbX > minThumbX + 0.5f) {
                brush->SetColor(pal.accent);
                renderTarget_->FillRoundedRectangle(
                    D2D1::RoundedRect(D2D1::RectF(minThumbX, cy - 2.0f, maxThumbX, cy + 2.0f), 2.0f, 2.0f),
                    brush.Get()
                );
            }

            const bool minHot =
                (draggingSliderRow_ == i && draggingRangeThumb_ == 0) ||
                (draggingSliderRow_ < 0 && hovered_.zone == HitZone::RowControl && hovered_.index == i && hovered_.segmentIndex == 0);
            const bool maxHot =
                (draggingSliderRow_ == i && draggingRangeThumb_ == 1) ||
                (draggingSliderRow_ < 0 && hovered_.zone == HitZone::RowControl && hovered_.index == i && hovered_.segmentIndex == 1);

            auto drawThumb = [&](float tx, bool hot) {
                const float r = hot ? 7.0f : 6.0f;
                brush->SetColor(pal.contentBg);
                renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tx, cy), r, r), brush.Get());
                brush->SetColor(hot ? pal.accentHover : pal.accent);
                renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(tx, cy), r, r), brush.Get(), 2.0f);
            };
            if (minHot && !maxHot) {
                drawThumb(maxThumbX, maxHot);
                drawThumb(minThumbX, minHot);
            } else {
                drawThumb(minThumbX, minHot);
                drawThumb(maxThumbX, maxHot);
            }

            const std::wstring valStr = FormatRowValue(row.id);
            brush->SetColor(pal.textPrimary);
            renderTarget_->DrawTextW(
                valStr.c_str(),
                static_cast<UINT32>(valStr.size()),
                valueFormat_.Get(),
                row.valueRect,
                brush.Get()
            );
        } else if (row.kind == ControlKind::Toggle) {
            const bool on = GetRowToggleValue(row.id);
            const float h = row.controlRect.bottom - row.controlRect.top;
            const float r = h * 0.5f;
            if (row.isPlaceholder) {
                brush->SetColor(pal.toggleDisabledBg);
            } else {
                brush->SetColor(on ? pal.accent : pal.toggleOffBg);
            }
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.controlRect, r, r), brush.Get());

            const float thumbR = r - 3.0f;
            const float thumbCx = on ? (row.controlRect.right - r) : (row.controlRect.left + r);
            const float thumbCy = (row.controlRect.top + row.controlRect.bottom) * 0.5f;
            brush->SetColor(pal.contentBg);
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbCx, thumbCy), thumbR, thumbR), brush.Get());
        } else if (row.kind == ControlKind::Segmented && !row.options.empty()) {
            // Soft recessed neutral track + crisp elevated white active segment
            brush->SetColor(pal.segmentTrackBg);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.controlRect, 7.0f, 7.0f), brush.Get());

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
                const bool isSegHover = (hovered_.zone == HitZone::RowControl && hovered_.index == i && hovered_.segmentIndex == s);
                if (isActive) {
                    brush->SetColor(pal.segmentActiveBg);
                    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sr, 5.5f, 5.5f), brush.Get());
                    brush->SetColor(pal.borderSubtle);
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(sr, 5.5f, 5.5f), brush.Get(), 0.9f);
                } else if (isSegHover) {
                    brush->SetColor(pal.navHover);
                    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sr, 5.5f, 5.5f), brush.Get());
                }
                brush->SetColor(isActive ? pal.textPrimary : pal.textSecondary);
                renderTarget_->DrawTextW(
                    row.options[s].c_str(),
                    static_cast<UINT32>(row.options[s].size()),
                    isActive ? centerMediumFormat_.Get() : centerSmallFormat_.Get(),
                    sr,
                    brush.Get()
                );
            }
        } else if (row.kind == ControlKind::ActionButton) {
            const bool updateBusy = isUpdateRow && IsUpdateActionDisabled(updateStatus_);
            const bool updatePrimary = isUpdateRow && IsUpdateActionPrimary(updateStatus_);
            const bool disabled = row.isPlaceholder || dimmedResetAll || updateBusy;
            const bool isHot = !disabled && (hovered_.zone == HitZone::RowControl && hovered_.index == i);
            const std::wstring effectiveActionLabel = isUpdateRow ? FormatUpdateActionLabel(updateStatus_) : row.actionLabel;

            if (updatePrimary && !disabled) {
                brush->SetColor(isHot ? pal.accentHover : pal.accent);
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.controlRect, 6.0f, 6.0f), brush.Get());
            } else {
                brush->SetColor(disabled ? pal.sidebarBg : (isHot ? pal.itemHover : pal.contentBg));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.controlRect, 6.0f, 6.0f), brush.Get());
                brush->SetColor(disabled ? pal.rowDivider : (isHot ? pal.borderStrong : pal.borderSubtle));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(row.controlRect, 6.0f, 6.0f), brush.Get(), 1.0f);
            }

            brush->SetColor(
                (updatePrimary && !disabled)
                    ? pal.contentBg
                    : (disabled ? pal.textMuted : (row.isExternalLink && isHot ? pal.accent : pal.textPrimary))
            );
            if (row.isExternalLink) {
                const D2D1_RECT_F lblRect = D2D1::RectF(
                    row.controlRect.left + 8.0f,
                    row.controlRect.top,
                    row.controlRect.right - 22.0f,
                    row.controlRect.bottom
                );
                renderTarget_->DrawTextW(
                    effectiveActionLabel.c_str(),
                    static_cast<UINT32>(effectiveActionLabel.size()),
                    centerMediumFormat_.Get(),
                    lblRect,
                    brush.Get()
                );
                ui::DrawExternalLinkIcon(
                    renderTarget_.Get(),
                    brush.Get(),
                    row.controlRect.right - 14.0f,
                    (row.controlRect.top + row.controlRect.bottom) * 0.5f,
                    4.6f
                );
            } else {
                renderTarget_->DrawTextW(
                    effectiveActionLabel.c_str(),
                    static_cast<UINT32>(effectiveActionLabel.size()),
                    centerMediumFormat_.Get(),
                    row.controlRect,
                    brush.Get()
                );
            }
        }

        // Per-item Reset-to-Default icon: ONLY shown when modified (zero idle clutter)
        if (row.hasReset && IsRowModified(row.id)) {
            const bool resetHover = (hovered_.zone == HitZone::RowReset && hovered_.index == i);
            const bool rowHover = (hoveredRowIndex_ == i);
            if (resetHover) {
                brush->SetColor(pal.itemHover);
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(row.resetBtnRect, 5.0f, 5.0f), brush.Get());
            }
            brush->SetColor(resetHover ? pal.accent : (rowHover ? pal.textPrimary : pal.resetActive));
            ui::DrawResetIcon(
                renderTarget_.Get(),
                d2dFactory_.Get(),
                brush.Get(),
                (row.resetBtnRect.left + row.resetBtnRect.right) * 0.5f,
                (row.resetBtnRect.top + row.resetBtnRect.bottom) * 0.5f,
                5.0f
            );
        }
    }

    renderTarget_->SetTransform(D2D1::Matrix3x2F::Identity());
    renderTarget_->PopAxisAlignedClip();

    // 4. Subtle scrollbar thumb
    if (maxScrollY_ > 1.0f) {
        brush->SetColor(pal.scrollbarThumb);
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(scrollbarThumbRect_, 2.5f, 2.5f), brush.Get());
    }

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        aboutBannerBitmap_.Reset();
        aboutBannerLoadAttempted_ = false;
        brandLogoBitmap_.Reset();
        brandLogoLoadAttempted_ = false;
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

            int nextHoverRow = -1;
            if (dipX >= kSidebarWidthDip && dipY >= kPageHeaderHeightDip) {
                const float contentY = dipY - kPageHeaderHeightDip + scrollY_;
                for (int i = 0; i < static_cast<int>(rows_.size()); ++i) {
                    if (IsRowVisible(rows_[i]) && PointInRect(dipX, contentY, rows_[i].rowRect)) {
                        nextHoverRow = i;
                        break;
                    }
                }
            }

            const HitResult hit = HitTest(dipX, dipY);
            if (hit.zone != hovered_.zone || hit.index != hovered_.index || hit.segmentIndex != hovered_.segmentIndex ||
                nextHoverRow != hoveredRowIndex_) {
                hovered_ = hit;
                hoveredRowIndex_ = nextHoverRow;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            mouseTracked_ = false;
            if (hovered_.zone != HitZone::None || hoveredRowIndex_ != -1) {
                hovered_ = {};
                hoveredRowIndex_ = -1;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_LBUTTONDOWN: {
            const float scale = 96.0f / static_cast<float>(dpi_);
            const float dipX = static_cast<float>(GET_X_LPARAM(lParam)) * scale;
            const float dipY = static_cast<float>(GET_Y_LPARAM(lParam)) * scale;
            const HitResult hit = HitTest(dipX, dipY);

            if (hit.zone == HitZone::NavItem && hit.index >= 0 && hit.index < 5) {
                const NavTab nextTab = static_cast<NavTab>(hit.index);
                if (nextTab != activeTab_) {
                    activeTab_ = nextTab;
                    scrollY_ = 0.0f;
                    hovered_ = {};
                    hoveredRowIndex_ = -1;
                    RecomputeLayout();
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (hit.zone == HitZone::ScrollbarThumb) {
                draggingScrollbar_ = true;
                scrollbarDragStartY_ = dipY;
                scrollbarDragStartScroll_ = scrollY_;
                ::SetCapture(hwnd);
                return 0;
            }
            if (hit.zone == HitZone::RowReset && hit.index >= 0) {
                ResetSingleSetting(rows_[hit.index].id);
                return 0;
            }
            if (hit.zone == HitZone::RowControl && hit.index >= 0) {
                const RowLayout& row = rows_[hit.index];
                if (row.kind == ControlKind::SliderFloat || row.kind == ControlKind::SliderInt) {
                    draggingSliderRow_ = hit.index;
                    draggingRangeThumb_ = -1;
                    ::SetCapture(hwnd);
                    ApplySliderFromDipX(draggingSliderRow_, dipX);
                } else if (row.kind == ControlKind::RangeSliderInt) {
                    draggingSliderRow_ = hit.index;
                    draggingRangeThumb_ = (hit.segmentIndex == 0) ? 0 : 1;
                    ::SetCapture(hwnd);
                    ApplySliderFromDipX(draggingSliderRow_, dipX);
                } else if (row.kind == ControlKind::Toggle) {
                    ApplyToggleClick(hit.index);
                } else if (row.kind == ControlKind::Segmented) {
                    ApplySegmentClick(hit.index, hit.segmentIndex);
                } else if (row.kind == ControlKind::ActionButton) {
                    TriggerActionClick(row.id);
                } else if (row.kind == ControlKind::CollapsibleHeader) {
                    const int groupIdx = static_cast<int>(row.collapsibleGroup);
                    if (groupIdx > 0 && groupIdx < 4) {
                        groupExpanded_[groupIdx] = !groupExpanded_[groupIdx];
                        RecomputeLayout();
                        ::InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }
            return 0;
        }

        case WM_LBUTTONUP:
            if (draggingSliderRow_ >= 0) {
                draggingSliderRow_ = -1;
                draggingRangeThumb_ = -1;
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
                draggingRangeThumb_ = -1;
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
