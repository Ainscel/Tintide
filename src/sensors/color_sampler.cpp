#include "sensors/color_sampler.hpp"

#include "core/logger.hpp"

#include <Windows.h>
#include <ShObjIdl_core.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <inspectable.h>
#include <wincodec.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <wrl/client.h>

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace tintide::sensors {

namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr auto kDynamicWallpaperInterval = std::chrono::milliseconds(1000);
constexpr auto kWallpaperModeRedetectInterval = std::chrono::milliseconds(5000);
constexpr DWORD kWgcInitialFrameTimeoutMs = 450;
constexpr DWORD kWgcFreshFrameWaitMs = 45;
constexpr UINT kPrintWindowFullContentFlag = 0x00000002u; // PW_RENDERFULLCONTENT
constexpr std::uint32_t kPrintWindowSentinelBgra = 0x01FE01FEu;

constexpr float kTaskbarInsideWeight = 2.6f;
constexpr float kAboveTaskbarWeight = 1.0f;

std::string FormatHwnd(HWND hwnd) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << reinterpret_cast<std::uintptr_t>(hwnd);
    return oss.str();
}

std::string FormatRgb(const RgbColor& c) {
    std::ostringstream oss;
    oss << "(" << static_cast<int>(std::lround(std::clamp(c.r, 0.0f, 1.0f) * 255.0f)) << ","
        << static_cast<int>(std::lround(std::clamp(c.g, 0.0f, 1.0f) * 255.0f)) << ","
        << static_cast<int>(std::lround(std::clamp(c.b, 0.0f, 1.0f) * 255.0f)) << ")";
    return oss.str();
}

std::string ToLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::string GetWindowClassNameUtf8(HWND hwnd) {
    wchar_t buf[128]{};
    const int len = ::GetClassNameW(hwnd, buf, static_cast<int>(std::size(buf)));
    if (len <= 0) {
        return {};
    }
    return Logger::WideToUtf8(std::wstring_view(buf, static_cast<std::size_t>(len)));
}

std::string GetProcessBaseNameUtf8(DWORD pid) {
    if (pid == 0) {
        return {};
    }
    UniqueHandle proc(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) {
        return {};
    }
    wchar_t pathBuf[1024]{};
    DWORD size = static_cast<DWORD>(std::size(pathBuf));
    if (!::QueryFullProcessImageNameW(proc.Get(), 0, pathBuf, &size) || size == 0) {
        return {};
    }
    return Logger::WideToUtf8(std::filesystem::path(std::wstring_view(pathBuf, size)).filename().wstring());
}

bool IsDynamicWallpaperProcess(std::string_view procLower) {
    return procLower.find("wallpaper") != std::string_view::npos ||
           procLower.find("lively") != std::string_view::npos;
}

SampleRectI ToSampleRect(const RectI& r) noexcept {
    return SampleRectI{r.left, r.top, r.right, r.bottom};
}

SampleRectI ToSampleRect(const RECT& r) noexcept {
    return SampleRectI{r.left, r.top, r.right, r.bottom};
}

bool SampleRectsEqual(const SampleRectI& a, const SampleRectI& b) noexcept {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

std::int64_t SampleRectIntersectArea(const SampleRectI& a, const SampleRectI& b) noexcept {
    if (!a.IsValid() || !b.IsValid()) {
        return 0;
    }
    const std::int32_t l = std::max(a.left, b.left);
    const std::int32_t t = std::max(a.top, b.top);
    const std::int32_t r = std::min(a.right, b.right);
    const std::int32_t bt = std::min(a.bottom, b.bottom);
    if (r <= l || bt <= t) {
        return 0;
    }
    return static_cast<std::int64_t>(r - l) * static_cast<std::int64_t>(bt - t);
}

struct DynamicWallpaperWindow {
    HWND childHwnd = nullptr;
    SampleRectI childRect{};
    HWND rootHwnd = nullptr;
    SampleRectI rootRect{};
};

// Finds all live dynamic wallpaper windows across all monitors (compatible with Build 26300 where
// WorkerW + WPEDesktopDX11Window are WS_CHILD inside top-level Progman, as well as legacy top-level WorkerW).
std::vector<DynamicWallpaperWindow> FindDynamicWallpaperWindows() {
    std::vector<DynamicWallpaperWindow> results;
    std::unordered_set<HWND> seenChildren;

    auto recordCandidate = [&](HWND child) {
        if (child == nullptr || seenChildren.contains(child) || !::IsWindowVisible(child)) {
            return;
        }
        DWORD pid = 0;
        ::GetWindowThreadProcessId(child, &pid);
        const std::string procLower = ToLowerAscii(GetProcessBaseNameUtf8(pid));
        if (!IsDynamicWallpaperProcess(procLower)) {
            return;
        }
        RECT childRc{};
        if (!::GetWindowRect(child, &childRc) ||
            (childRc.right - childRc.left) < 320 ||
            (childRc.bottom - childRc.top) < 200) {
            return;
        }
        HWND rootHwnd = ::GetAncestor(child, GA_ROOT);
        if (rootHwnd == nullptr) {
            rootHwnd = child;
        }
        RECT rootRc{};
        if (!::GetWindowRect(rootHwnd, &rootRc) ||
            (rootRc.right - rootRc.left) <= 0 ||
            (rootRc.bottom - rootRc.top) <= 0) {
            rootRc = childRc;
        }
        seenChildren.insert(child);
        results.push_back(DynamicWallpaperWindow{
            child,
            ToSampleRect(childRc),
            rootHwnd,
            ToSampleRect(rootRc)
        });
    };

    struct ChildEnumCtx {
        std::function<void(HWND)>* recordFn = nullptr;
    };
    std::function<void(HWND)> recordWrapper = recordCandidate;
    ChildEnumCtx childCtx{&recordWrapper};

    auto inspectTree = [&](HWND root) {
        if (root == nullptr) {
            return;
        }
        ::EnumChildWindows(
            root,
            [](HWND child, LPARAM lParam) -> BOOL {
                auto* ctx = reinterpret_cast<ChildEnumCtx*>(lParam);
                (*ctx->recordFn)(child);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&childCtx)
        );
    };

    if (HWND progman = ::FindWindowW(L"Progman", nullptr)) {
        inspectTree(progman);
    }

    struct TopEnumCtx {
        std::function<void(HWND)>* recordFn = nullptr;
        ChildEnumCtx* childCtx = nullptr;
    };
    TopEnumCtx topCtx{&recordWrapper, &childCtx};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL {
            auto* ctx = reinterpret_cast<TopEnumCtx*>(lParam);
            if (!::IsWindowVisible(hwnd)) {
                return TRUE;
            }
            const std::string cls = GetWindowClassNameUtf8(hwnd);
            if (cls == "WorkerW") {
                ::EnumChildWindows(
                    hwnd,
                    [](HWND child, LPARAM lp) -> BOOL {
                        auto* cc = reinterpret_cast<ChildEnumCtx*>(lp);
                        (*cc->recordFn)(child);
                        return TRUE;
                    },
                    reinterpret_cast<LPARAM>(ctx->childCtx)
                );
            } else {
                (*ctx->recordFn)(hwnd);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&topCtx)
    );

    return results;
}

const DynamicWallpaperWindow* MatchDynamicWallpaperForMonitor(
    const std::vector<DynamicWallpaperWindow>& windows,
    const TaskbarGeometry& geom
) noexcept {
    const SampleRectI monRect = ToSampleRect(geom.monitorRect);
    const SampleRectI tbRect = ToSampleRect(geom.taskbarRect);
    const DynamicWallpaperWindow* best = nullptr;
    std::int64_t bestArea = 0;

    for (const auto& w : windows) {
        if (!DoesWindowCoverMonitorWallpaper(w.childRect, monRect, tbRect)) {
            continue;
        }
        const std::int64_t area = SampleRectIntersectArea(w.childRect, monRect);
        if (best == nullptr || area > bestArea) {
            best = &w;
            bestArea = area;
        }
    }
    return best;
}

float WallpaperPaletteMaxDelta(const WallpaperPalette& a, const WallpaperPalette& b) noexcept {
    float m = 0.0f;
    m = std::max(m, OklabDistance(a.deep, b.deep));
    m = std::max(m, OklabDistance(a.blue, b.blue));
    m = std::max(m, OklabDistance(a.skyMist, b.skyMist));
    m = std::max(m, OklabDistance(a.lavender, b.lavender));
    m = std::max(m, OklabDistance(a.peach, b.peach));
    return m;
}

struct MonitorStaticWallpaperEntry {
    SampleRectI monitorRect{};
    std::wstring path;
};

struct StaticWallpaperSnapshot {
    std::vector<MonitorStaticWallpaperEntry> monitors;
    std::wstring fallbackPath;
    DESKTOP_WALLPAPER_POSITION position = DWPOS_FILL;
    bool hasSolidColor = false;
    RgbColor solidColor{};
};

struct StaticWallpaperInfo {
    std::wstring path;
    DESKTOP_WALLPAPER_POSITION position = DWPOS_FILL;
    bool hasSolidColor = false;
    RgbColor solidColor{};
};

StaticWallpaperSnapshot QueryAllStaticWallpapers() {
    StaticWallpaperSnapshot snap{};

    ComPtr<IDesktopWallpaper> desktopWallpaper;
    if (SUCCEEDED(::CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&desktopWallpaper))) &&
        desktopWallpaper) {
        UINT count = 0;
        if (SUCCEEDED(desktopWallpaper->GetMonitorDevicePathCount(&count)) && count > 0) {
            snap.monitors.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                LPWSTR monIdRaw = nullptr;
                if (SUCCEEDED(desktopWallpaper->GetMonitorDevicePathAt(i, &monIdRaw)) && monIdRaw != nullptr) {
                    const std::wstring monId(monIdRaw);
                    ::CoTaskMemFree(monIdRaw);

                    RECT monRect{};
                    const HRESULT hrRect = desktopWallpaper->GetMonitorRECT(monId.c_str(), &monRect);
                    if (FAILED(hrRect) || hrRect == S_FALSE) {
                        continue;
                    }
                    const SampleRectI sampleMonRect = ToSampleRect(monRect);
                    if (!sampleMonRect.IsValid()) {
                        continue;
                    }

                    std::wstring wpPath;
                    LPWSTR wpRaw = nullptr;
                    if (SUCCEEDED(desktopWallpaper->GetWallpaper(monId.c_str(), &wpRaw)) && wpRaw != nullptr) {
                        wpPath = wpRaw;
                        ::CoTaskMemFree(wpRaw);
                    }
                    snap.monitors.push_back(MonitorStaticWallpaperEntry{sampleMonRect, std::move(wpPath)});
                }
            }
        }
        DESKTOP_WALLPAPER_POSITION pos = DWPOS_FILL;
        if (SUCCEEDED(desktopWallpaper->GetPosition(&pos))) {
            snap.position = pos;
        }
        COLORREF bg = 0;
        if (SUCCEEDED(desktopWallpaper->GetBackgroundColor(&bg))) {
            snap.hasSolidColor = true;
            snap.solidColor = RgbColor{
                static_cast<float>(GetRValue(bg)) / 255.0f,
                static_cast<float>(GetGValue(bg)) / 255.0f,
                static_cast<float>(GetBValue(bg)) / 255.0f
            };
        }
    }

    if (snap.monitors.empty()) {
        wchar_t spiBuf[MAX_PATH * 2]{};
        if (::SystemParametersInfoW(SPI_GETDESKWALLPAPER, static_cast<UINT>(std::size(spiBuf)), spiBuf, 0)) {
            snap.fallbackPath = spiBuf;
        }
    }

    return snap;
}

StaticWallpaperInfo ResolveStaticWallpaperForMonitor(
    const StaticWallpaperSnapshot& snap,
    const SampleRectI& monitorRect
) {
    StaticWallpaperInfo info{};
    info.position = snap.position;
    info.hasSolidColor = snap.hasSolidColor;
    info.solidColor = snap.solidColor;

    for (const auto& entry : snap.monitors) {
        if (SampleRectsEqual(entry.monitorRect, monitorRect)) {
            info.path = entry.path;
            return info;
        }
    }

    const MonitorStaticWallpaperEntry* best = nullptr;
    std::int64_t bestArea = 0;
    for (const auto& entry : snap.monitors) {
        const std::int64_t area = SampleRectIntersectArea(entry.monitorRect, monitorRect);
        if (area > bestArea) {
            bestArea = area;
            best = &entry;
        }
    }
    if (best != nullptr) {
        info.path = best->path;
        return info;
    }

    if (!snap.monitors.empty()) {
        info.path = snap.monitors.front().path;
    } else {
        info.path = snap.fallbackPath;
    }
    return info;
}

SampleRectI ComputeVirtualDesktopRect(const std::vector<ScreenColorSamplerRequest>& screens) noexcept {
    bool hasAny = false;
    SampleRectI bounds{};
    for (const auto& s : screens) {
        const SampleRectI mon = ToSampleRect(s.taskbarGeom.monitorRect);
        if (!mon.IsValid()) {
            continue;
        }
        if (!hasAny) {
            bounds = mon;
            hasAny = true;
        } else {
            bounds.left = std::min(bounds.left, mon.left);
            bounds.top = std::min(bounds.top, mon.top);
            bounds.right = std::max(bounds.right, mon.right);
            bounds.bottom = std::max(bounds.bottom, mon.bottom);
        }
    }
    if (!hasAny) {
        const int vx = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int vy = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int vw = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int vh = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw > 0 && vh > 0) {
            return SampleRectI{vx, vy, vx + vw, vy + vh};
        }
    }
    return bounds;
}

bool SampleStaticWallpaperWithWic(
    IWICImagingFactory* wicFactory,
    const StaticWallpaperInfo& wpInfo,
    const TaskbarGeometry& geom,
    const SampleRectI& virtualDesktopRect,
    WallpaperSampleMode mode,
    std::vector<SamplePixel>& outPixels,
    std::string& outError
) {
    outPixels.clear();
    if (wpInfo.path.empty()) {
        if (wpInfo.hasSolidColor) {
            outPixels.push_back(SamplePixel{wpInfo.solidColor.r, wpInfo.solidColor.g, wpInfo.solidColor.b, 1.0f});
            return true;
        }
        outError = "Static wallpaper path is empty and no solid background color reported.";
        return false;
    }

    if (wicFactory == nullptr) {
        outError = "WIC imaging factory not initialized.";
        return false;
    }

    std::error_code ec;
    if (!std::filesystem::exists(wpInfo.path, ec)) {
        outError = "Static wallpaper file does not exist: " + Logger::WideToUtf8(wpInfo.path);
        return false;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = wicFactory->CreateDecoderFromFilename(
        wpInfo.path.c_str(),
        nullptr,
        GENERIC_READ,
        WICDecodeMetadataCacheOnDemand,
        &decoder
    );
    if (FAILED(hr) || !decoder) {
        outError = "WIC CreateDecoderFromFilename failed: " + Logger::FormatHResult(hr);
        return false;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) {
        outError = "WIC GetFrame(0) failed: " + Logger::FormatHResult(hr);
        return false;
    }

    UINT imgW = 0;
    UINT imgH = 0;
    hr = frame->GetSize(&imgW, &imgH);
    if (FAILED(hr) || imgW == 0 || imgH == 0) {
        outError = "WIC GetSize failed: " + Logger::FormatHResult(hr);
        return false;
    }

    ComPtr<IWICFormatConverter> converter;
    hr = wicFactory->CreateFormatConverter(&converter);
    if (FAILED(hr) || !converter) {
        outError = "WIC CreateFormatConverter failed: " + Logger::FormatHResult(hr);
        return false;
    }

    hr = converter->Initialize(
        frame.Get(),
        GUID_WICPixelFormat32bppBGRA,
        WICBitmapDitherTypeNone,
        nullptr,
        0.0f,
        WICBitmapPaletteTypeCustom
    );
    if (FAILED(hr)) {
        outError = "WIC FormatConverter::Initialize failed: " + Logger::FormatHResult(hr);
        return false;
    }

    const WallpaperRoiPx cropRoi = ComputeStaticWallpaperCropRoi(
        imgW,
        imgH,
        ToSampleRect(geom.monitorRect),
        ToSampleRect(geom.taskbarRect),
        virtualDesktopRect,
        wpInfo.position == DWPOS_FILL,
        wpInfo.position == DWPOS_SPAN,
        mode
    );
    if (!cropRoi.valid) {
        outError = "ComputeStaticWallpaperCropRoi returned invalid ROI.";
        return false;
    }

    const INT srcX = static_cast<INT>(cropRoi.left);
    const INT srcY = static_cast<INT>(cropRoi.top);
    const INT srcW = std::max<INT>(1, static_cast<INT>(cropRoi.right - cropRoi.left));
    const INT srcH = std::max<INT>(1, static_cast<INT>(cropRoi.bottom - cropRoi.top));
    WICRect wicRect{srcX, srcY, srcW, srcH};

    if (mode != WallpaperSampleMode::Taskbar) {
        // Clip to the monitor's exact wallpaper region, then downscale via WIC Fant filter
        // to at most 96x54 (~20 KB buffer) instead of copying a full 4K/8K bitmap into RAM.
        ComPtr<IWICBitmapClipper> clipper;
        hr = wicFactory->CreateBitmapClipper(&clipper);
        if (FAILED(hr) || !clipper) {
            outError = "WIC CreateBitmapClipper failed: " + Logger::FormatHResult(hr);
            return false;
        }
        hr = clipper->Initialize(converter.Get(), &wicRect);
        if (FAILED(hr)) {
            outError = "WIC BitmapClipper::Initialize failed: " + Logger::FormatHResult(hr);
            return false;
        }

        constexpr double kMaxScaledW = 96.0;
        constexpr double kMaxScaledH = 54.0;
        const double scale = std::min(1.0, std::min(kMaxScaledW / static_cast<double>(srcW), kMaxScaledH / static_cast<double>(srcH)));
        const UINT scaledW = std::max<UINT>(1u, static_cast<UINT>(std::lround(static_cast<double>(srcW) * scale)));
        const UINT scaledH = std::max<UINT>(1u, static_cast<UINT>(std::lround(static_cast<double>(srcH) * scale)));

        ComPtr<IWICBitmapScaler> scaler;
        hr = wicFactory->CreateBitmapScaler(&scaler);
        if (FAILED(hr) || !scaler) {
            outError = "WIC CreateBitmapScaler failed: " + Logger::FormatHResult(hr);
            return false;
        }
        hr = scaler->Initialize(clipper.Get(), scaledW, scaledH, WICBitmapInterpolationModeFant);
        if (FAILED(hr)) {
            hr = scaler->Initialize(clipper.Get(), scaledW, scaledH, WICBitmapInterpolationModeLinear);
        }
        if (FAILED(hr)) {
            outError = "WIC BitmapScaler::Initialize failed: " + Logger::FormatHResult(hr);
            return false;
        }

        const UINT stride = scaledW * 4u;
        std::vector<std::uint8_t> buf(static_cast<std::size_t>(stride) * static_cast<std::size_t>(scaledH));
        WICRect scaledRect{0, 0, static_cast<INT>(scaledW), static_cast<INT>(scaledH)};
        hr = scaler->CopyPixels(&scaledRect, stride, static_cast<UINT>(buf.size()), buf.data());
        if (FAILED(hr)) {
            outError = "WIC scaled CopyPixels failed: " + Logger::FormatHResult(hr);
            return false;
        }

        const bool applyFocalWeight = (mode == WallpaperSampleMode::Focal);
        outPixels.reserve(static_cast<std::size_t>(scaledW) * static_cast<std::size_t>(scaledH));
        const float invW = 1.0f / static_cast<float>(scaledW);
        const float invH = 1.0f / static_cast<float>(scaledH);
        for (UINT y = 0; y < scaledH; ++y) {
            const float normY = (static_cast<float>(y) + 0.5f) * invH;
            const std::uint8_t* row = buf.data() + static_cast<std::size_t>(y) * stride;
            for (UINT x = 0; x < scaledW; ++x) {
                const float normX = (static_cast<float>(x) + 0.5f) * invW;
                const float weight = applyFocalWeight ? ComputeFocalSpatialWeight(normX, normY) : 1.0f;
                const std::uint8_t b = row[static_cast<std::size_t>(x) * 4u + 0u];
                const std::uint8_t g = row[static_cast<std::size_t>(x) * 4u + 1u];
                const std::uint8_t r = row[static_cast<std::size_t>(x) * 4u + 2u];
                outPixels.push_back(SamplePixel{
                    static_cast<float>(r) / 255.0f,
                    static_cast<float>(g) / 255.0f,
                    static_cast<float>(b) / 255.0f,
                    weight
                });
            }
        }
        return !outPixels.empty();
    }

    const UINT stride = static_cast<UINT>(srcW) * 4u;
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(stride) * static_cast<std::size_t>(srcH));

    hr = converter->CopyPixels(&wicRect, stride, static_cast<UINT>(buf.size()), buf.data());
    if (FAILED(hr)) {
        outError = "WIC CopyPixels failed: " + Logger::FormatHResult(hr);
        return false;
    }

    const INT stepX = std::max<INT>(1, srcW / 64);
    const INT stepY = std::max<INT>(1, srcH / 18);
    outPixels.reserve(1280);
    for (INT y = 0; y < srcH; y += stepY) {
        const std::uint8_t* row = buf.data() + static_cast<std::size_t>(y) * stride;
        for (INT x = 0; x < srcW; x += stepX) {
            const std::uint8_t b = row[static_cast<std::size_t>(x) * 4u + 0u];
            const std::uint8_t g = row[static_cast<std::size_t>(x) * 4u + 1u];
            const std::uint8_t r = row[static_cast<std::size_t>(x) * 4u + 2u];
            outPixels.push_back(SamplePixel{
                static_cast<float>(r) / 255.0f,
                static_cast<float>(g) / 255.0f,
                static_cast<float>(b) / 255.0f,
                1.0f
            });
        }
    }

    return !outPixels.empty();
}

enum class CaptureStatus : std::uint8_t {
    Ok = 0,
    Failed = 1,
    BlankOrDrm = 2,
    Unchanged = 3
};

struct RoiRectPx {
    UINT left = 0;
    UINT top = 0;
    UINT right = 0;
    UINT bottom = 0;
    UINT taskbarSplitY = 0;
    bool useSplitWeighting = false;
    bool fullFrameGrid = false;
    bool applyFocalWeight = false;
};

class ScopedGdiSelect {
public:
    ScopedGdiSelect(HDC dc, HGDIOBJ obj) noexcept
        : dc_(dc), prev_(dc != nullptr && obj != nullptr ? ::SelectObject(dc, obj) : nullptr) {}

    ~ScopedGdiSelect() noexcept {
        if (dc_ != nullptr && prev_ != nullptr && prev_ != HGDI_ERROR) {
            ::SelectObject(dc_, prev_);
        }
    }

    ScopedGdiSelect(const ScopedGdiSelect&) = delete;
    ScopedGdiSelect& operator=(const ScopedGdiSelect&) = delete;

private:
    HDC dc_ = nullptr;
    HGDIOBJ prev_ = nullptr;
};

// Zero-WGC application window capturer using PrintWindow(PW_RENDERFULLCONTENT) into a cached top-down
// 32bpp BGRA DIB section. Completely avoids DWM WGC/MPO hardware cursor plane toggles.
class PrintWindowCapturer {
public:
    template <typename RoiBuilderFn>
    CaptureStatus CaptureRegion(
        HWND targetHwnd,
        RoiBuilderFn&& buildRoi,
        std::vector<SamplePixel>& outPixels,
        std::string& outError
    ) {
        outPixels.clear();
        PreparedCapture prep{};
        if (!PrepareAndCapture(targetHwnd, buildRoi, prep, outError)) {
            return CaptureStatus::Failed;
        }

        const UINT roiW = prep.roi.right - prep.roi.left;
        const UINT roiH = prep.roi.bottom - prep.roi.top;
        const UINT stepX = std::max<UINT>(1u, roiW / 56u);
        const UINT stepY = std::max<UINT>(1u, roiH / 16u);
        outPixels.reserve(1024);

        struct RawSample {
            std::uint32_t bgra = 0;
            float weight = 1.0f;
        };
        std::vector<RawSample> rawSamples;
        rawSamples.reserve(1024);

        std::uint64_t totalSamples = 0;
        std::uint64_t sentinelSamples = 0;
        std::uint64_t zeroBgraSamples = 0;
        std::uint64_t opaqueAlphaSamples = 0;
        const auto* basePixels = static_cast<const std::uint32_t*>(dibBits_);

        for (UINT y = 0; y < roiH; y += stepY) {
            const UINT absVisibleY = prep.roi.top + y;
            const UINT dibY = prep.cropTop + absVisibleY;
            const float weight = (prep.roi.useSplitWeighting && absVisibleY >= prep.roi.taskbarSplitY)
                ? kTaskbarInsideWeight
                : kAboveTaskbarWeight;
            const std::uint32_t* row = basePixels + static_cast<std::size_t>(dibY) * static_cast<std::size_t>(dibW_);

            for (UINT x = 0; x < roiW; x += stepX) {
                const UINT dibX = prep.cropLeft + prep.roi.left + x;
                const std::uint32_t bgra = row[dibX];
                ++totalSamples;
                if (bgra == kPrintWindowSentinelBgra) {
                    ++sentinelSamples;
                    continue;
                }
                if (bgra == 0u) {
                    ++zeroBgraSamples;
                }
                if ((bgra >> 24u) >= 32u) {
                    ++opaqueAlphaSamples;
                }
                rawSamples.push_back(RawSample{bgra, weight});
            }
        }

        // If the captured window writes a real alpha channel (WinUI/UWP/Chromium/DWM), discard
        // transparent outer frame/shadow margin pixels (alpha < 32) so they are never read as black.
        const bool filterTransparentAlpha = (opaqueAlphaSamples > 0u);
        for (const auto& s : rawSamples) {
            if (filterTransparentAlpha && (s.bgra >> 24u) < 32u) {
                continue;
            }
            const std::uint8_t b = static_cast<std::uint8_t>(s.bgra & 0xFFu);
            const std::uint8_t g = static_cast<std::uint8_t>((s.bgra >> 8u) & 0xFFu);
            const std::uint8_t r = static_cast<std::uint8_t>((s.bgra >> 16u) & 0xFFu);
            outPixels.push_back(SamplePixel{
                static_cast<float>(r) / 255.0f,
                static_cast<float>(g) / 255.0f,
                static_cast<float>(b) / 255.0f,
                s.weight
            });
        }

        if (totalSamples == 0 || outPixels.empty() || sentinelSamples == totalSamples || zeroBgraSamples == totalSamples) {
            outPixels.clear();
            outError = "PrintWindow ROI was unpainted or completely zeroed (falling back to WGC).";
            return CaptureStatus::BlankOrDrm;
        }
        return CaptureStatus::Ok;
    }

    template <typename RoiBuilderFn>
    CaptureStatus CaptureWindowRows(
        HWND targetHwnd,
        RoiBuilderFn&& buildRoi,
        int denseBottomRows,
        std::vector<WindowStripRow>& outRows,
        std::string& outError
    ) {
        outRows.clear();
        PreparedCapture prep{};
        if (!PrepareAndCapture(targetHwnd, buildRoi, prep, outError)) {
            return CaptureStatus::Failed;
        }

        const UINT roiW = prep.roi.right - prep.roi.left;
        const UINT roiH = prep.roi.bottom - prep.roi.top;
        const UINT stepX = std::max<UINT>(1u, roiW / 48u);
        outRows.reserve(roiH);

        struct RawRow {
            UINT rawDist = 0;
            std::vector<std::uint32_t> bgraSamples;
        };
        std::vector<RawRow> rawRows;
        rawRows.reserve(roiH);

        std::uint64_t totalSamples = 0;
        std::uint64_t sentinelSamples = 0;
        std::uint64_t zeroBgraSamples = 0;
        std::uint64_t opaqueAlphaSamples = 0;
        const auto* basePixels = static_cast<const std::uint32_t*>(dibBits_);

        // Pass 1: collect non-sentinel pixels bottom-up and detect whether window writes an alpha channel.
        for (UINT dist = 0; dist < roiH; ++dist) {
            if (static_cast<int>(dist) > denseBottomRows && (dist % 2u) != 0u) {
                continue;
            }
            const UINT visibleY = prep.roi.top + ((roiH - 1u) - dist);
            const UINT dibY = prep.cropTop + visibleY;
            const std::uint32_t* rowPtr = basePixels + static_cast<std::size_t>(dibY) * static_cast<std::size_t>(dibW_);

            RawRow rawRow{};
            rawRow.rawDist = dist;
            rawRow.bgraSamples.reserve(52);

            for (UINT x = 0; x < roiW; x += stepX) {
                const UINT dibX = prep.cropLeft + prep.roi.left + x;
                const std::uint32_t bgra = rowPtr[dibX];
                ++totalSamples;
                if (bgra == kPrintWindowSentinelBgra) {
                    ++sentinelSamples;
                    continue;
                }
                if (bgra == 0u) {
                    ++zeroBgraSamples;
                }
                if ((bgra >> 24u) >= 32u) {
                    ++opaqueAlphaSamples;
                }
                rawRow.bgraSamples.push_back(bgra);
            }

            if (!rawRow.bgraSamples.empty()) {
                rawRows.push_back(std::move(rawRow));
            }
        }

        // Pass 2: if the window writes alpha (WinUI/UWP/Chromium/DWM), filter out transparent
        // DWM frame/shadow margin pixels (alpha < 32) and rebase distFromBottomPx from the first
        // real opaque row so outer transparent margins are never misread as a black border.
        const bool filterTransparentAlpha = (opaqueAlphaSamples > 0u);
        bool foundFirstOpaqueRow = false;
        UINT firstOpaqueDist = 0;

        for (const auto& rawRow : rawRows) {
            WindowStripRow rowOut{};
            rowOut.pixels.reserve(rawRow.bgraSamples.size());
            for (std::uint32_t bgra : rawRow.bgraSamples) {
                if (filterTransparentAlpha && (bgra >> 24u) < 32u) {
                    continue;
                }
                const std::uint8_t b = static_cast<std::uint8_t>(bgra & 0xFFu);
                const std::uint8_t g = static_cast<std::uint8_t>((bgra >> 8u) & 0xFFu);
                const std::uint8_t r = static_cast<std::uint8_t>((bgra >> 16u) & 0xFFu);
                rowOut.pixels.push_back(SamplePixel{
                    static_cast<float>(r) / 255.0f,
                    static_cast<float>(g) / 255.0f,
                    static_cast<float>(b) / 255.0f,
                    1.0f
                });
            }
            if (!rowOut.pixels.empty()) {
                if (!foundFirstOpaqueRow) {
                    firstOpaqueDist = rawRow.rawDist;
                    foundFirstOpaqueRow = true;
                }
                rowOut.distFromBottomPx = static_cast<int>(rawRow.rawDist - firstOpaqueDist);
                outRows.push_back(std::move(rowOut));
            }
        }

        if (totalSamples == 0 || outRows.empty() || sentinelSamples == totalSamples || zeroBgraSamples == totalSamples) {
            outRows.clear();
            outError = "PrintWindow rows were unpainted or completely zeroed (falling back to WGC).";
            return CaptureStatus::BlankOrDrm;
        }
        return CaptureStatus::Ok;
    }

    void ReleaseBuffers() noexcept {
        dibBitmap_.Reset();
        memDc_.Reset();
        dibBits_ = nullptr;
        dibW_ = 0;
        dibH_ = 0;
    }

private:
    struct PreparedCapture {
        UINT cropLeft = 0;
        UINT cropTop = 0;
        UINT cropW = 0;
        UINT cropH = 0;
        RoiRectPx roi{};
    };

    template <typename RoiBuilderFn>
    bool PrepareAndCapture(
        HWND targetHwnd,
        RoiBuilderFn&& buildRoi,
        PreparedCapture& outPrep,
        std::string& outError
    ) {
        if (targetHwnd == nullptr || !::IsWindow(targetHwnd) || !::IsWindowVisible(targetHwnd) || ::IsIconic(targetHwnd)) {
            outError = "Target window invalid, hidden, or minimized";
            return false;
        }
        if (::IsHungAppWindow(targetHwnd)) {
            outError = "Target window is hung; skipping PrintWindow";
            return false;
        }

        RECT winRect{};
        if (!::GetWindowRect(targetHwnd, &winRect)) {
            outError = "GetWindowRect failed: " + Logger::FormatWin32Error(::GetLastError());
            return false;
        }
        const int winW = winRect.right - winRect.left;
        const int winH = winRect.bottom - winRect.top;
        if (winW <= 8 || winH <= 8 || winW > 8192 || winH > 8192) {
            outError = "Window rect out of bounds (" + std::to_string(winW) + "x" + std::to_string(winH) + ")";
            return false;
        }

        // Align visible window coordinates to DWMWA_EXTENDED_FRAME_BOUNDS (strips invisible Win11 resize/maximize border).
        UINT cropLeft = 0;
        UINT cropTop = 0;
        UINT cropW = static_cast<UINT>(winW);
        UINT cropH = static_cast<UINT>(winH);

        RECT dwmRect{};
        const HRESULT hrDwm = ::DwmGetWindowAttribute(
            targetHwnd,
            DWMWA_EXTENDED_FRAME_BOUNDS,
            &dwmRect,
            sizeof(dwmRect)
        );
        if (SUCCEEDED(hrDwm)) {
            const int dwmW = dwmRect.right - dwmRect.left;
            const int dwmH = dwmRect.bottom - dwmRect.top;
            const bool zoomedLag = ::IsZoomed(targetHwnd) &&
                (static_cast<double>(dwmW) < static_cast<double>(winW) * 0.85 ||
                 static_cast<double>(dwmH) < static_cast<double>(winH) * 0.85);
            if (!zoomedLag && dwmW >= 8 && dwmH >= 8) {
                const int relL = std::clamp<int>(dwmRect.left - winRect.left, 0, winW - 1);
                const int relT = std::clamp<int>(dwmRect.top - winRect.top, 0, winH - 1);
                const int relR = std::clamp<int>(dwmRect.right - winRect.left, relL + 1, winW);
                const int relB = std::clamp<int>(dwmRect.bottom - winRect.top, relT + 1, winH);
                if ((relR - relL) >= 8 && (relB - relT) >= 8) {
                    cropLeft = static_cast<UINT>(relL);
                    cropTop = static_cast<UINT>(relT);
                    cropW = static_cast<UINT>(relR - relL);
                    cropH = static_cast<UINT>(relB - relT);
                }
            }
        }

        if (!EnsureDib(static_cast<UINT>(winW), static_cast<UINT>(winH))) {
            outError = "EnsureDib failed for " + std::to_string(winW) + "x" + std::to_string(winH);
            return false;
        }

        RoiRectPx roi = buildRoi(cropW, cropH);
        roi.left = std::min(roi.left, cropW - 1u);
        roi.right = std::clamp(roi.right, roi.left + 1u, cropW);
        roi.top = std::min(roi.top, cropH - 1u);
        roi.bottom = std::clamp(roi.bottom, roi.top + 1u, cropH);

        // Pre-fill only the ROI rows with a sentinel value so we can tell unpainted areas apart from true black.
        auto* basePixels = static_cast<std::uint32_t*>(dibBits_);
        const UINT dibRowStart = cropTop + roi.top;
        const UINT dibRowEnd = std::min<UINT>(dibH_, cropTop + roi.bottom);
        const UINT dibColStart = cropLeft + roi.left;
        const UINT dibColEnd = std::min<UINT>(dibW_, cropLeft + roi.right);
        for (UINT y = dibRowStart; y < dibRowEnd; ++y) {
            std::uint32_t* rowPtr = basePixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(dibW_);
            std::fill(rowPtr + dibColStart, rowPtr + dibColEnd, kPrintWindowSentinelBgra);
        }

        ScopedGdiSelect sel(memDc_.Get(), dibBitmap_.Get());
        if (!::PrintWindow(targetHwnd, memDc_.Get(), kPrintWindowFullContentFlag)) {
            outError = "PrintWindow(PW_RENDERFULLCONTENT) failed: " + Logger::FormatWin32Error(::GetLastError());
            return false;
        }
        ::GdiFlush();

        outPrep.cropLeft = cropLeft;
        outPrep.cropTop = cropTop;
        outPrep.cropW = cropW;
        outPrep.cropH = cropH;
        outPrep.roi = roi;
        return true;
    }

    bool EnsureDib(UINT width, UINT height) {
        if (!memDc_) {
            memDc_.Reset(::CreateCompatibleDC(nullptr));
            if (!memDc_) {
                LogWarn("ColorSampler", "CreateCompatibleDC failed: " + Logger::FormatWin32Error(::GetLastError()));
                return false;
            }
        }

        const bool oversized = (dibW_ > width * 2u && dibW_ > 1920u) || (dibH_ > height * 2u && dibH_ > 1080u);
        if (dibBitmap_ && dibBits_ != nullptr && dibW_ >= width && dibH_ >= height && !oversized) {
            return true;
        }

        dibBitmap_.Reset();
        dibBits_ = nullptr;
        dibW_ = 0;
        dibH_ = 0;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = static_cast<LONG>(width);
        bmi.bmiHeader.biHeight = -static_cast<LONG>(height); // Top-down DIB
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HBITMAP hbmp = ::CreateDIBSection(memDc_.Get(), &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (hbmp == nullptr || bits == nullptr) {
            LogWarn("ColorSampler", "CreateDIBSection failed: " + Logger::FormatWin32Error(::GetLastError()));
            return false;
        }

        dibBitmap_.Reset(hbmp);
        dibBits_ = bits;
        dibW_ = width;
        dibH_ = height;
        return true;
    }

    UniqueMemDc memDc_;
    UniqueGdiObject dibBitmap_;
    void* dibBits_ = nullptr;
    UINT dibW_ = 0;
    UINT dibH_ = 0;
};

enum class WgcStreamRole : std::uint8_t {
    Wallpaper = 0,
    PrimaryWindow = 1,
    SecondaryWindow = 2
};

struct WgcStreamKey {
    WgcStreamRole role = WgcStreamRole::Wallpaper;
    std::uint64_t id = 0; // Wallpaper: HWND as uint64; Window: taskbarKey

    [[nodiscard]] bool operator==(const WgcStreamKey&) const noexcept = default;
};

struct WgcStreamKeyHash {
    std::size_t operator()(const WgcStreamKey& k) const noexcept {
        return std::hash<std::uint64_t>{}(k.id) ^ (static_cast<std::size_t>(k.role) * 0x9E3779B97F4A7C15ull);
    }
};

WgcStreamKey MakeWallpaperStreamKey(HWND rootHwnd) noexcept {
    return WgcStreamKey{
        WgcStreamRole::Wallpaper,
        static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(rootHwnd))
    };
}

WgcStreamKey MakeWindowStreamKey(std::uint64_t taskbarKey, bool isSecondary) noexcept {
    return WgcStreamKey{
        isSecondary ? WgcStreamRole::SecondaryWindow : WgcStreamRole::PrimaryWindow,
        taskbarKey
    };
}

// Persistent WGC stream that avoids per-sample session creation/teardown and omits
// IsCursorCaptureEnabled(false) so Windows 11 DWM never churns the hardware cursor plane.
class WgcPersistentStream {
public:
    enum class GrabResult : std::uint8_t {
        FreshFrame = 0,
        Unchanged = 1,
        Failed = 2
    };

    WgcPersistentStream() = default;
    ~WgcPersistentStream() { Close("dtor"); }

    WgcPersistentStream(const WgcPersistentStream&) = delete;
    WgcPersistentStream& operator=(const WgcPersistentStream&) = delete;

    void Close(const char* reason = nullptr) noexcept {
        const HWND prevHwnd = boundHwnd_;
        const std::string prevTag = slotTag_;

        try {
            if (framePool_ && hasFrameToken_) {
                framePool_.FrameArrived(frameToken_);
                hasFrameToken_ = false;
            }
            if (item_ && hasClosedToken_) {
                item_.Closed(closedToken_);
                hasClosedToken_ = false;
            }
            if (session_) {
                session_.Close();
                session_ = nullptr;
            }
            if (framePool_) {
                framePool_.Close();
                framePool_ = nullptr;
            }
            item_ = nullptr;
        } catch (...) {
            session_ = nullptr;
            framePool_ = nullptr;
            item_ = nullptr;
            hasFrameToken_ = false;
            hasClosedToken_ = false;
        }

        boundHwnd_ = nullptr;
        slotTag_.clear();
        poolSize_ = {0, 0};
        itemClosed_.store(false);
        hasDeliveredInitialFrame_ = false;

        if (prevHwnd != nullptr && reason != nullptr && std::string_view(reason) != "dtor") {
            LogDebug(
                "ColorSampler",
                "Closed persistent WGC stream [" + prevTag + "] for " + FormatHwnd(prevHwnd) +
                    " (reason=" + reason + ")."
            );
        }
    }

    [[nodiscard]] bool IsBoundTo(HWND hwnd) const noexcept {
        return boundHwnd_ != nullptr && boundHwnd_ == hwnd && !itemClosed_.load() && session_ != nullptr && framePool_ != nullptr;
    }

    GrabResult GrabFrame(
        const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& winrtDevice,
        bool borderApiPresent,
        bool& loggedBorderWarn,
        HWND targetHwnd,
        const char* slotTag,
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& outFrame,
        std::string& outError
    ) {
        outFrame = nullptr;
        if (!winrtDevice || targetHwnd == nullptr || !::IsWindow(targetHwnd)) {
            Close("invalid-target");
            outError = "WGC device unavailable or target HWND invalid";
            return GrabResult::Failed;
        }

        if (!frameEvent_) {
            frameEvent_.Reset(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
            if (!frameEvent_) {
                outError = "CreateEventW(wgcFrameEvent) failed: " + Logger::FormatWin32Error(::GetLastError());
                return GrabResult::Failed;
            }
        }

        try {
            if (!IsBoundTo(targetHwnd)) {
                if (!Open(winrtDevice, borderApiPresent, loggedBorderWarn, targetHwnd, slotTag, outError)) {
                    return GrabResult::Failed;
                }
            }

            if (!hasDeliveredInitialFrame_) {
                auto frame = WaitAndPullLatestFrame(kWgcInitialFrameTimeoutMs);
                if (!frame) {
                    Close("initial-timeout");
                    outError = "Persistent WGC initial frame timeout (" + std::to_string(kWgcInitialFrameTimeoutMs) +
                               "ms) for " + FormatHwnd(targetHwnd);
                    return GrabResult::Failed;
                }
                SyncPoolSizeIfNeeded(winrtDevice, frame.ContentSize());
                hasDeliveredInitialFrame_ = true;
                outFrame = std::move(frame);
                return GrabResult::FreshFrame;
            }

            // Pool uses 2 buffers: drain stale older buffer while keeping the newest buffered frame.
            // Freeing at least 1 buffer allows DWM to push a fresh frame within ~16ms if animating,
            // while holding 'latest' guarantees single-shot updates during sleep are never lost.
            winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame latest{nullptr};
            while (auto next = framePool_.TryGetNextFrame()) {
                if (latest) {
                    latest.Close();
                }
                latest = std::move(next);
            }

            if (!latest) {
                return GrabResult::Unchanged;
            }

            ::ResetEvent(frameEvent_.Get());
            if (::WaitForSingleObject(frameEvent_.Get(), kWgcFreshFrameWaitMs) == WAIT_OBJECT_0) {
                while (auto newer = framePool_.TryGetNextFrame()) {
                    latest.Close();
                    latest = std::move(newer);
                }
            }

            if (itemClosed_.load()) {
                latest.Close();
                Close("item-closed");
                outError = "Captured window closed";
                return GrabResult::Failed;
            }

            SyncPoolSizeIfNeeded(winrtDevice, latest.ContentSize());
            outFrame = std::move(latest);
            return GrabResult::FreshFrame;
        } catch (const winrt::hresult_error& ex) {
            Close("winrt-exception");
            outError = "WinRT persistent WGC exception " + Logger::FormatHResult(ex.code()) +
                       " (" + Logger::WideToUtf8(ex.message().c_str()) + ")";
            return GrabResult::Failed;
        }
    }

private:
    bool Open(
        const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& winrtDevice,
        bool borderApiPresent,
        bool& loggedBorderWarn,
        HWND targetHwnd,
        const char* slotTag,
        std::string& outError
    ) {
        Close("rebind");

        auto interop = winrt::get_activation_factory<
            winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
            IGraphicsCaptureItemInterop>();

        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
        const HRESULT hrCreate = interop->CreateForWindow(
            targetHwnd,
            winrt::guid_of<ABI::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
            winrt::put_abi(item)
        );
        if (FAILED(hrCreate) || !item) {
            outError = "CreateForWindow(" + FormatHwnd(targetHwnd) + ") failed: " + Logger::FormatHResult(hrCreate);
            return false;
        }

        const auto itemSize = item.Size();
        if (itemSize.Width <= 4 || itemSize.Height <= 4) {
            outError = "Capture item size too small (" + std::to_string(itemSize.Width) + "x" +
                       std::to_string(itemSize.Height) + ")";
            return false;
        }

        auto framePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDevice,
            winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            2,
            itemSize
        );
        auto session = framePool.CreateCaptureSession(item);

        if (borderApiPresent) {
            try {
                session.IsBorderRequired(false);
            } catch (const winrt::hresult_error& ex) {
                if (!loggedBorderWarn) {
                    loggedBorderWarn = true;
                    LogWarn(
                        "ColorSampler",
                        "IsBorderRequired(false) failed: " + Logger::FormatHResult(ex.code())
                    );
                }
            }
        }
        // Intentionally do NOT call session.IsCursorCaptureEnabled(false):
        // toggling cursor exclusion on Win11 DWM disturbs hardware cursor / MPO planes and causes pointer flicker.
        // Our 60-30-10 dominant cluster extractor naturally ignores tiny pointer pixels.

        ::ResetEvent(frameEvent_.Get());
        itemClosed_.store(false);

        HANDLE rawEv = frameEvent_.Get();
        closedToken_ = item.Closed(
            [this, rawEv](const winrt::Windows::Graphics::Capture::GraphicsCaptureItem&,
                          const winrt::Windows::Foundation::IInspectable&) {
                itemClosed_.store(true);
                ::SetEvent(rawEv);
            }
        );
        hasClosedToken_ = true;

        frameToken_ = framePool.FrameArrived(
            [rawEv](const winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool&,
                    const winrt::Windows::Foundation::IInspectable&) {
                ::SetEvent(rawEv);
            }
        );
        hasFrameToken_ = true;

        session.StartCapture();

        item_ = std::move(item);
        framePool_ = std::move(framePool);
        session_ = std::move(session);
        boundHwnd_ = targetHwnd;
        slotTag_ = (slotTag != nullptr) ? slotTag : "unknown";
        poolSize_ = itemSize;
        hasDeliveredInitialFrame_ = false;

        LogDebug(
            "ColorSampler",
            "Opened persistent WGC stream [" + slotTag_ + "] for " + FormatHwnd(targetHwnd) +
                " (" + std::to_string(itemSize.Width) + "x" + std::to_string(itemSize.Height) +
                ", borderless=" + (borderApiPresent ? "YES" : "NO") + ", cursorExclusion=OFF)."
        );
        return true;
    }

    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame WaitAndPullLatestFrame(DWORD timeoutMs) {
        if (auto immediate = framePool_.TryGetNextFrame()) {
            return immediate;
        }
        const DWORD waitRes = ::WaitForSingleObject(frameEvent_.Get(), timeoutMs);
        if (waitRes != WAIT_OBJECT_0 || itemClosed_.load()) {
            return nullptr;
        }
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame latest{nullptr};
        while (auto next = framePool_.TryGetNextFrame()) {
            if (latest) {
                latest.Close();
            }
            latest = std::move(next);
        }
        return latest;
    }

    void SyncPoolSizeIfNeeded(
        const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& winrtDevice,
        const winrt::Windows::Graphics::SizeInt32& contentSize
    ) {
        if (contentSize.Width > 4 && contentSize.Height > 4 &&
            (contentSize.Width != poolSize_.Width || contentSize.Height != poolSize_.Height)) {
            framePool_.Recreate(
                winrtDevice,
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,
                contentSize
            );
            poolSize_ = contentSize;
        }
    }

    HWND boundHwnd_ = nullptr;
    std::string slotTag_;
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item_{nullptr};
    winrt::event_token closedToken_{};
    bool hasClosedToken_ = false;
    std::atomic<bool> itemClosed_{false};

    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool framePool_{nullptr};
    winrt::event_token frameToken_{};
    bool hasFrameToken_ = false;
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    winrt::Windows::Graphics::SizeInt32 poolSize_{0, 0};
    UniqueHandle frameEvent_;
    bool hasDeliveredInitialFrame_ = false;
};

// Persistent multi-key borderless WGC capturer (one reusable stream per unique wallpaper root HWND
// and per-screen window fallback slot).
class WgcPersistentCapturer {
public:
    bool Initialize() {
        supported_ = winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported();
        borderApiPresent_ = winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
            L"Windows.Graphics.Capture.GraphicsCaptureSession",
            L"IsBorderRequired"
        );
        if (!supported_) {
            LogWarn("ColorSampler", "Windows.Graphics.Capture is not supported on this system.");
            return false;
        }

        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        const HRESULT hrDev = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            static_cast<UINT>(std::size(levels)),
            D3D11_SDK_VERSION,
            &d3dDevice_,
            nullptr,
            &d3dContext_
        );
        if (FAILED(hrDev) || !d3dDevice_ || !d3dContext_) {
            LogError("ColorSampler", "D3D11CreateDevice(WGC sampler) failed: " + Logger::FormatHResult(hrDev));
            return false;
        }

        ComPtr<IDXGIDevice> dxgiDevice;
        const HRESULT hrDxgi = d3dDevice_.As(&dxgiDevice);
        if (FAILED(hrDxgi) || !dxgiDevice) {
            LogError("ColorSampler", "QI IDXGIDevice failed: " + Logger::FormatHResult(hrDxgi));
            return false;
        }

        winrt::com_ptr<::IInspectable> inspectable;
        const HRESULT hrWrap = ::CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectable.put());
        if (FAILED(hrWrap) || !inspectable) {
            LogError("ColorSampler", "CreateDirect3D11DeviceFromDXGIDevice failed: " + Logger::FormatHResult(hrWrap));
            return false;
        }
        winrtDevice_ = inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
        return true;
    }

    [[nodiscard]] bool IsReady() const noexcept {
        return supported_ && d3dDevice_ != nullptr && winrtDevice_ != nullptr;
    }

    void CloseKey(WgcStreamKey key, const char* reason) noexcept {
        auto it = streams_.find(key);
        if (it != streams_.end()) {
            if (it->second) {
                it->second->Close(reason);
            }
            streams_.erase(it);
        }
    }

    void CloseWindowStreamsForScreen(std::uint64_t taskbarKey, const char* reason) noexcept {
        CloseKey(MakeWindowStreamKey(taskbarKey, false), reason);
        CloseKey(MakeWindowStreamKey(taskbarKey, true), reason);
    }

    void PruneWallpaperStreamsExcept(const std::unordered_set<HWND>& activeRoots, const char* reason) noexcept {
        for (auto it = streams_.begin(); it != streams_.end();) {
            if (it->first.role == WgcStreamRole::Wallpaper) {
                HWND rootHwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(it->first.id));
                if (!activeRoots.contains(rootHwnd)) {
                    if (it->second) {
                        it->second->Close(reason);
                    }
                    it = streams_.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }

    void CloseAll(const char* reason) noexcept {
        for (auto& [key, stream] : streams_) {
            (void)key;
            if (stream) {
                stream->Close(reason);
            }
        }
        streams_.clear();
    }

    bool RecoverIfDeviceLost() {
        if (!d3dDevice_) {
            return Initialize();
        }
        const HRESULT reason = d3dDevice_->GetDeviceRemovedReason();
        if (reason == S_OK) {
            return true;
        }
        LogWarn(
            "ColorSampler",
            "WGC sampler D3D11 device lost (" + Logger::FormatHResult(reason) + "); recreating sampler D3D11 device."
        );
        CloseAll("d3d-device-lost");
        stagingTex_.Reset();
        stagingW_ = 0;
        stagingH_ = 0;
        stagingFmt_ = DXGI_FORMAT_UNKNOWN;
        winrtDevice_ = nullptr;
        d3dContext_.Reset();
        d3dDevice_.Reset();
        return Initialize();
    }

    WgcPersistentStream::GrabResult GrabFrameForKey(
        WgcStreamKey key,
        const char* slotTag,
        HWND targetHwnd,
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& outFrame,
        std::string& outError
    ) {
        outFrame = nullptr;
        if (!IsReady() || targetHwnd == nullptr || !::IsWindow(targetHwnd)) {
            CloseKey(key, "not-ready");
            outError = "WGC not ready or invalid HWND";
            return WgcPersistentStream::GrabResult::Failed;
        }

        auto& streamPtr = streams_[key];
        if (!streamPtr) {
            streamPtr = std::make_unique<WgcPersistentStream>();
        }
        return streamPtr->GrabFrame(
            winrtDevice_,
            borderApiPresent_,
            loggedBorderWarn_,
            targetHwnd,
            slotTag,
            outFrame,
            outError
        );
    }

    template <typename RoiBuilderFn>
    CaptureStatus CaptureRegion(
        WgcStreamKey key,
        const char* slotTag,
        HWND targetHwnd,
        RoiBuilderFn&& buildRoi,
        std::vector<SamplePixel>& outPixels,
        std::string& outError
    ) {
        outPixels.clear();
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame capturedFrame{nullptr};
        const auto grab = GrabFrameForKey(key, slotTag, targetHwnd, capturedFrame, outError);
        if (grab == WgcPersistentStream::GrabResult::Unchanged) {
            return CaptureStatus::Unchanged;
        }
        if (grab != WgcPersistentStream::GrabResult::FreshFrame || !capturedFrame) {
            return CaptureStatus::Failed;
        }

        const CaptureStatus readStatus = ReadRoiSamples(capturedFrame, buildRoi, outPixels, outError);
        capturedFrame.Close();
        return readStatus;
    }

    template <typename RoiBuilderFn>
    CaptureStatus CaptureWindowRows(
        WgcStreamKey key,
        const char* slotTag,
        HWND targetHwnd,
        RoiBuilderFn&& buildRoi,
        int denseBottomRows,
        std::vector<WindowStripRow>& outRows,
        std::string& outError
    ) {
        outRows.clear();
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame capturedFrame{nullptr};
        const auto grab = GrabFrameForKey(key, slotTag, targetHwnd, capturedFrame, outError);
        if (grab == WgcPersistentStream::GrabResult::Unchanged) {
            return CaptureStatus::Unchanged;
        }
        if (grab != WgcPersistentStream::GrabResult::FreshFrame || !capturedFrame) {
            return CaptureStatus::Failed;
        }

        const CaptureStatus readStatus = ReadRoiRows(capturedFrame, buildRoi, denseBottomRows, outRows, outError);
        capturedFrame.Close();
        return readStatus;
    }

    template <typename RoiBuilderFn>
    CaptureStatus ReadRoiSamples(
        const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame,
        RoiBuilderFn&& buildRoi,
        std::vector<SamplePixel>& outPixels,
        std::string& outError
    ) {
        outPixels.clear();
        auto surface = frame.Surface();
        auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> srcTex;
        const HRESULT hrTex = access->GetInterface(IID_PPV_ARGS(&srcTex));
        if (FAILED(hrTex) || !srcTex) {
            outError = "IDirect3DDxgiInterfaceAccess::GetInterface failed: " + Logger::FormatHResult(hrTex);
            return CaptureStatus::Failed;
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);
        const auto contentSize = frame.ContentSize();
        const UINT frameW = std::min<UINT>(srcDesc.Width, static_cast<UINT>(std::max<int>(1, contentSize.Width)));
        const UINT frameH = std::min<UINT>(srcDesc.Height, static_cast<UINT>(std::max<int>(1, contentSize.Height)));
        if (frameW <= 2 || frameH <= 2) {
            outError = "Frame content size too small.";
            return CaptureStatus::Failed;
        }

        RoiRectPx roi = buildRoi(frameW, frameH);
        roi.left = std::min(roi.left, frameW - 1u);
        roi.right = std::clamp(roi.right, roi.left + 1u, frameW);
        roi.top = std::min(roi.top, frameH - 1u);
        roi.bottom = std::clamp(roi.bottom, roi.top + 1u, frameH);

        const UINT roiW = roi.right - roi.left;
        const UINT roiH = roi.bottom - roi.top;

        if (!EnsureStagingTexture(roiW, roiH, srcDesc.Format)) {
            outError = "EnsureStagingTexture failed.";
            return CaptureStatus::Failed;
        }

        D3D11_BOX box{};
        box.left = roi.left;
        box.top = roi.top;
        box.front = 0;
        box.right = roi.right;
        box.bottom = roi.bottom;
        box.back = 1;
        d3dContext_->CopySubresourceRegion(stagingTex_.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hrMap = d3dContext_->Map(stagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hrMap)) {
            outError = "ID3D11DeviceContext::Map failed: " + Logger::FormatHResult(hrMap);
            return CaptureStatus::Failed;
        }

        const UINT targetGridX = roi.fullFrameGrid ? 80u : 56u;
        const UINT targetGridY = roi.fullFrameGrid ? 45u : 16u;
        const UINT stepX = std::max<UINT>(1u, roiW / targetGridX);
        const UINT stepY = std::max<UINT>(1u, roiH / targetGridY);
        outPixels.reserve(roi.fullFrameGrid ? 4096u : 1024u);

        std::uint64_t totalSamples = 0;
        std::uint64_t zeroAlphaAndZeroRgb = 0;
        const auto* basePtr = static_cast<const std::uint8_t*>(mapped.pData);
        const float invRoiW = 1.0f / static_cast<float>(std::max<UINT>(1u, roiW));
        const float invRoiH = 1.0f / static_cast<float>(std::max<UINT>(1u, roiH));

        for (UINT y = 0; y < roiH; y += stepY) {
            const UINT absY = roi.top + y;
            const float normY = (static_cast<float>(y) + 0.5f) * invRoiH;
            const auto* row = basePtr + static_cast<std::size_t>(y) * mapped.RowPitch;
            for (UINT x = 0; x < roiW; x += stepX) {
                const std::uint8_t b = row[static_cast<std::size_t>(x) * 4u + 0u];
                const std::uint8_t g = row[static_cast<std::size_t>(x) * 4u + 1u];
                const std::uint8_t r = row[static_cast<std::size_t>(x) * 4u + 2u];
                const std::uint8_t a = row[static_cast<std::size_t>(x) * 4u + 3u];
                ++totalSamples;
                if (a == 0u && r == 0u && g == 0u && b == 0u) {
                    ++zeroAlphaAndZeroRgb;
                    continue;
                }
                float weight = 1.0f;
                if (roi.applyFocalWeight) {
                    const float normX = (static_cast<float>(x) + 0.5f) * invRoiW;
                    weight = ComputeFocalSpatialWeight(normX, normY);
                } else if (roi.useSplitWeighting && absY >= roi.taskbarSplitY) {
                    weight = kTaskbarInsideWeight;
                } else if (roi.useSplitWeighting) {
                    weight = kAboveTaskbarWeight;
                }
                outPixels.push_back(SamplePixel{
                    static_cast<float>(r) / 255.0f,
                    static_cast<float>(g) / 255.0f,
                    static_cast<float>(b) / 255.0f,
                    weight
                });
            }
        }

        d3dContext_->Unmap(stagingTex_.Get(), 0);

        if (totalSamples == 0 || outPixels.empty() || zeroAlphaAndZeroRgb == totalSamples) {
            outError = "Captured ROI was completely transparent/blank (DRM or empty surface).";
            return CaptureStatus::BlankOrDrm;
        }
        return CaptureStatus::Ok;
    }

private:

    template <typename RoiBuilderFn>
    CaptureStatus ReadRoiRows(
        const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame,
        RoiBuilderFn&& buildRoi,
        int denseBottomRows,
        std::vector<WindowStripRow>& outRows,
        std::string& outError
    ) {
        auto surface = frame.Surface();
        auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        ComPtr<ID3D11Texture2D> srcTex;
        const HRESULT hrTex = access->GetInterface(IID_PPV_ARGS(&srcTex));
        if (FAILED(hrTex) || !srcTex) {
            outError = "IDirect3DDxgiInterfaceAccess::GetInterface failed: " + Logger::FormatHResult(hrTex);
            return CaptureStatus::Failed;
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);
        const auto contentSize = frame.ContentSize();
        const UINT frameW = std::min<UINT>(srcDesc.Width, static_cast<UINT>(std::max<int>(1, contentSize.Width)));
        const UINT frameH = std::min<UINT>(srcDesc.Height, static_cast<UINT>(std::max<int>(1, contentSize.Height)));
        if (frameW <= 2 || frameH <= 2) {
            outError = "Frame content size too small.";
            return CaptureStatus::Failed;
        }

        RoiRectPx roi = buildRoi(frameW, frameH);
        roi.left = std::min(roi.left, frameW - 1u);
        roi.right = std::clamp(roi.right, roi.left + 1u, frameW);
        roi.top = std::min(roi.top, frameH - 1u);
        roi.bottom = std::clamp(roi.bottom, roi.top + 1u, frameH);

        const UINT roiW = roi.right - roi.left;
        const UINT roiH = roi.bottom - roi.top;

        if (!EnsureStagingTexture(roiW, roiH, srcDesc.Format)) {
            outError = "EnsureStagingTexture failed.";
            return CaptureStatus::Failed;
        }

        D3D11_BOX box{};
        box.left = roi.left;
        box.top = roi.top;
        box.front = 0;
        box.right = roi.right;
        box.bottom = roi.bottom;
        box.back = 1;
        d3dContext_->CopySubresourceRegion(stagingTex_.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT hrMap = d3dContext_->Map(stagingTex_.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hrMap)) {
            outError = "ID3D11DeviceContext::Map failed: " + Logger::FormatHResult(hrMap);
            return CaptureStatus::Failed;
        }

        const UINT stepX = std::max<UINT>(1u, roiW / 48u);
        outRows.reserve(roiH);

        std::uint64_t totalSamples = 0;
        std::uint64_t zeroAlphaAndZeroRgb = 0;
        const auto* basePtr = static_cast<const std::uint8_t*>(mapped.pData);

        // Iterate bottom-up, skipping transparent outer margin pixels (alpha < 32) and rebasing
        // distFromBottomPx = 0 to the first real opaque bottom row.
        bool foundFirstOpaqueRow = false;
        UINT firstOpaqueDist = 0;
        for (UINT dist = 0; dist < roiH; ++dist) {
            if (static_cast<int>(dist) > denseBottomRows && (dist % 2u) != 0u) {
                continue;
            }
            const UINT y = (roiH - 1u) - dist;
            const auto* rowPtr = basePtr + static_cast<std::size_t>(y) * mapped.RowPitch;

            WindowStripRow rowOut{};
            rowOut.pixels.reserve(52);

            for (UINT x = 0; x < roiW; x += stepX) {
                const std::uint8_t b = rowPtr[static_cast<std::size_t>(x) * 4u + 0u];
                const std::uint8_t g = rowPtr[static_cast<std::size_t>(x) * 4u + 1u];
                const std::uint8_t r = rowPtr[static_cast<std::size_t>(x) * 4u + 2u];
                const std::uint8_t a = rowPtr[static_cast<std::size_t>(x) * 4u + 3u];
                ++totalSamples;
                if (a == 0u && r == 0u && g == 0u && b == 0u) {
                    ++zeroAlphaAndZeroRgb;
                    continue;
                }
                if (a < 32u) {
                    continue;
                }
                rowOut.pixels.push_back(SamplePixel{
                    static_cast<float>(r) / 255.0f,
                    static_cast<float>(g) / 255.0f,
                    static_cast<float>(b) / 255.0f,
                    1.0f
                });
            }

            if (!rowOut.pixels.empty()) {
                if (!foundFirstOpaqueRow) {
                    firstOpaqueDist = dist;
                    foundFirstOpaqueRow = true;
                }
                rowOut.distFromBottomPx = static_cast<int>(dist - firstOpaqueDist);
                outRows.push_back(std::move(rowOut));
            }
        }

        d3dContext_->Unmap(stagingTex_.Get(), 0);

        if (totalSamples == 0 || outRows.empty() || zeroAlphaAndZeroRgb == totalSamples) {
            outError = "Captured window rows were completely transparent/blank (DRM or empty surface).";
            return CaptureStatus::BlankOrDrm;
        }
        return CaptureStatus::Ok;
    }

    bool EnsureStagingTexture(UINT width, UINT height, DXGI_FORMAT format) {
        if (stagingTex_ && stagingW_ >= width && stagingH_ >= height && stagingFmt_ == format) {
            return true;
        }
        stagingTex_.Reset();
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = std::max(width, 64u);
        desc.Height = std::max(height, 64u);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        const HRESULT hr = d3dDevice_->CreateTexture2D(&desc, nullptr, &stagingTex_);
        if (FAILED(hr)) {
            LogWarn("ColorSampler", "CreateTexture2D(staging) failed: " + Logger::FormatHResult(hr));
            return false;
        }
        stagingW_ = desc.Width;
        stagingH_ = desc.Height;
        stagingFmt_ = format;
        return true;
    }

    bool supported_ = false;
    bool borderApiPresent_ = false;
    bool loggedBorderWarn_ = false;

    ComPtr<ID3D11Device> d3dDevice_;
    ComPtr<ID3D11DeviceContext> d3dContext_;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrtDevice_{nullptr};
    ComPtr<ID3D11Texture2D> stagingTex_;
    UINT stagingW_ = 0;
    UINT stagingH_ = 0;
    DXGI_FORMAT stagingFmt_ = DXGI_FORMAT_UNKNOWN;
    std::unordered_map<WgcStreamKey, std::unique_ptr<WgcPersistentStream>, WgcStreamKeyHash> streams_;
};

RoiRectPx BuildWallpaperRoi(
    UINT frameW,
    UINT frameH,
    const SampleRectI& captureRootRect,
    const TaskbarGeometry& geom,
    WallpaperSampleMode mode
) noexcept {
    const WallpaperRoiPx mapped = ComputeDynamicWallpaperRoi(
        frameW,
        frameH,
        captureRootRect,
        ToSampleRect(geom.monitorRect),
        ToSampleRect(geom.taskbarRect),
        mode
    );
    RoiRectPx roi{};
    roi.fullFrameGrid = (mode != WallpaperSampleMode::Taskbar);
    roi.applyFocalWeight = (mode == WallpaperSampleMode::Focal);
    if (mapped.valid) {
        roi.left = mapped.left;
        roi.top = mapped.top;
        roi.right = mapped.right;
        roi.bottom = mapped.bottom;
        roi.taskbarSplitY = mapped.taskbarSplitY;
        roi.useSplitWeighting = mapped.useSplitWeighting;
        return roi;
    }

    // Degenerate fallback if rootRect was stale: sample bottom strip or full frame
    roi.left = 0;
    roi.right = frameW;
    roi.bottom = frameH;
    roi.top = (mode == WallpaperSampleMode::Taskbar && frameH > 64u) ? (frameH - 64u) : 0u;
    roi.taskbarSplitY = roi.top;
    roi.useSplitWeighting = false;
    return roi;
}

RoiRectPx BuildWindowAdaptiveStripRoi(
    UINT frameW,
    UINT frameH,
    const TaskbarGeometry& geom
) noexcept {
    RoiRectPx roi{};
    const UINT edgeSkipX = std::min<UINT>(12u, frameW / 12u);
    // Capture all the way down to physical row 0 (frameH - 1) so borderStartPx (0 or 1)
    // and upward adaptive border detection (up to ~10px logical) have pixel-accurate bottom rows,
    // plus ~34px logical of content rows above any detected border.
    const UINT stripH = static_cast<UINT>(std::clamp(
        static_cast<int>(std::lround(44.0f * std::max(1.0f, geom.dpiScale))),
        36,
        68
    ));
    roi.left = edgeSkipX;
    roi.right = (frameW > edgeSkipX * 2u) ? (frameW - edgeSkipX) : frameW;
    roi.top = (frameH > stripH) ? (frameH - stripH) : 0u;
    roi.bottom = frameH;
    return roi;
}

RoiRectPx BuildWindowRoi(
    UINT frameW,
    UINT frameH,
    const PigmentTargetWindow& target,
    const TaskbarGeometry& geom
) noexcept {
    RoiRectPx roi{};
    const UINT edgeSkipBottom = std::min<UINT>(3u, frameH / 8u);
    const UINT edgeSkipX = std::min<UINT>(12u, frameW / 12u);

    if (!target.isDippedSmallWindow) {
        // Maximized or Win11 snapped window: sample bottom ~28-44px strip directly touching taskbar top edge
        const UINT stripH = static_cast<UINT>(std::clamp(
            static_cast<int>(std::lround(32.0f * std::max(1.0f, geom.dpiScale))),
            24,
            48
        ));
        const UINT safeBottom = (frameH > edgeSkipBottom) ? (frameH - edgeSkipBottom) : frameH;
        const UINT safeTop = (safeBottom > stripH) ? (safeBottom - stripH) : 0u;
        roi.left = edgeSkipX;
        roi.right = (frameW > edgeSkipX * 2u) ? (frameW - edgeSkipX) : frameW;
        roi.top = safeTop;
        roi.bottom = std::max(safeTop + 1u, safeBottom);
        return roi;
    }

    // Dipped small window: strictly sample the slice currently inside the taskbar (windowRect ∩ taskbarRect)
    const std::int32_t winW = std::max<std::int32_t>(1, target.bounds.Width());
    const std::int32_t winH = std::max<std::int32_t>(1, target.bounds.Height());

    const std::int32_t interLeft = std::max(target.bounds.left, geom.taskbarRect.left);
    const std::int32_t interRight = std::min(target.bounds.right, geom.taskbarRect.right);
    const std::int32_t interTop = std::max(target.bounds.top, geom.taskbarRect.top);
    const std::int32_t interBottom = std::min(target.bounds.bottom, geom.taskbarRect.bottom);

    const float scaleX = static_cast<float>(frameW) / static_cast<float>(winW);
    const float scaleY = static_cast<float>(frameH) / static_cast<float>(winH);

    int relLeft = static_cast<int>(std::floor(static_cast<float>(interLeft - target.bounds.left) * scaleX));
    int relRight = static_cast<int>(std::ceil(static_cast<float>(interRight - target.bounds.left) * scaleX));
    int relTop = static_cast<int>(std::floor(static_cast<float>(interTop - target.bounds.top) * scaleY));
    int relBottom = static_cast<int>(std::ceil(static_cast<float>(interBottom - target.bounds.top) * scaleY));

    // Strip bottom 3px window border only if the window's bottom edge is inside/above taskbar bottom
    // and the taskbar intersection slice is tall enough to remain non-empty.
    if (target.bounds.bottom <= geom.taskbarRect.bottom &&
        (relBottom - relTop) > static_cast<int>(edgeSkipBottom) + 2) {
        relBottom -= static_cast<int>(edgeSkipBottom);
    }

    const int interSpanX = std::max(1, relRight - relLeft);
    const int dipEdgeSkipX = std::min<int>(static_cast<int>(edgeSkipX), interSpanX / 6);
    const int safeLeft = std::clamp(relLeft + dipEdgeSkipX, 0, static_cast<int>(frameW) - 1);
    const int safeRight = std::clamp(relRight - dipEdgeSkipX, safeLeft + 1, static_cast<int>(frameW));
    const int safeTop = std::clamp(relTop, 0, static_cast<int>(frameH) - 1);
    const int safeBottom = std::clamp(relBottom, safeTop + 1, static_cast<int>(frameH));

    roi.left = static_cast<UINT>(safeLeft);
    roi.right = static_cast<UINT>(safeRight);
    roi.top = static_cast<UINT>(safeTop);
    roi.bottom = static_cast<UINT>(safeBottom);
    return roi;
}

} // namespace

ColorSampler::~ColorSampler() {
    Stop();
}

bool ColorSampler::Start(UpdateCallback callback) {
    if (started_.exchange(true)) {
        return true;
    }

    onUpdate_ = std::move(callback);
    wakeEvent_.Reset(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!wakeEvent_) {
        LogError("ColorSampler", "CreateEventW(wake) failed: " + Logger::FormatWin32Error(::GetLastError()));
        started_.store(false);
        return false;
    }

    worker_ = std::jthread([this](std::stop_token st) {
        WorkerMain(st);
    });
    LogInfo("ColorSampler", "Started dedicated MTA color sampler thread.");
    return true;
}

void ColorSampler::Stop() {
    if (!started_.exchange(false)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.request_stop();
        if (wakeEvent_) {
            ::SetEvent(wakeEvent_.Get());
        }
        worker_.join();
    }
    wakeEvent_.Reset();
    LogInfo("ColorSampler", "Stopped color sampler thread.");
}

void ColorSampler::UpdateRequest(
    const ColorSamplerRequest& request,
    bool forceImmediateWindow,
    bool forceImmediateWallpaper
) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool wpModeChanged = (request_.wallpaperSampleMode != request.wallpaperSampleMode);
        const bool winSamplingChanged =
            (request_.windowSampleMode != request.windowSampleMode) ||
            (request_.windowBorderStartPx != request.windowBorderStartPx) ||
            (request_.colorDebounceLevel != request.colorDebounceLevel);
        const bool wokeFromOff = (!request_.liveEnabled && request.liveEnabled) ||
                                 (request_.isSleeping && !request.isSleeping);

        auto findPrevScreen = [&](std::uint64_t key) -> const ScreenColorSamplerRequest* {
            for (const auto& prev : request_.screens) {
                if (prev.taskbarKey == key) {
                    return &prev;
                }
            }
            return nullptr;
        };

        std::unordered_set<std::uint64_t> activeKeys;
        activeKeys.reserve(request.screens.size());

        for (const auto& s : request.screens) {
            activeKeys.insert(s.taskbarKey);
            const auto* prev = findPrevScreen(s.taskbarKey);
            auto& flags = pendingByScreen_[s.taskbarKey];

            const bool isNewScreen = (prev == nullptr);
            const bool unSuppressed = (prev != nullptr && prev->isSuppressed && !s.isSuppressed);
            const bool geomChanged = isNewScreen ||
                !SampleRectsEqual(ToSampleRect(prev->taskbarGeom.taskbarRect), ToSampleRect(s.taskbarGeom.taskbarRect)) ||
                !SampleRectsEqual(ToSampleRect(prev->taskbarGeom.monitorRect), ToSampleRect(s.taskbarGeom.monitorRect));
            const bool targetChanged = isNewScreen ||
                (prev->primaryWindow.id != s.primaryWindow.id) ||
                (prev->primaryWindow.isDippedSmallWindow != s.primaryWindow.isDippedSmallWindow);
            const bool secondaryChanged = isNewScreen ||
                (prev->secondaryWindow.id != s.secondaryWindow.id) ||
                (prev->secondaryWindow.isDippedSmallWindow != s.secondaryWindow.isDippedSmallWindow);
            const bool dipMoved = !isNewScreen &&
                s.primaryWindow.isDippedSmallWindow &&
                (std::abs(prev->primaryWindow.bounds.bottom - s.primaryWindow.bounds.bottom) >= 6 ||
                 std::abs(prev->primaryWindow.bounds.top - s.primaryWindow.bounds.top) >= 6 ||
                 std::abs(prev->primaryWindow.bounds.left - s.primaryWindow.bounds.left) >= 20);

            if (forceImmediateWindow || targetChanged || dipMoved || winSamplingChanged || wokeFromOff || unSuppressed) {
                flags.forceImmediateWindow = true;
                if (dipMoved || targetChanged || winSamplingChanged) {
                    flags.agileWindowCommit = true;
                }
            }
            if (s.secondaryWindow.id != 0 &&
                (forceImmediateWindow || secondaryChanged || winSamplingChanged || wokeFromOff || unSuppressed)) {
                flags.forceImmediateSecondary = true;
                if (secondaryChanged || winSamplingChanged) {
                    flags.agileSecondaryCommit = true;
                }
            }
            if (forceImmediateWallpaper || wpModeChanged || wokeFromOff || unSuppressed || geomChanged) {
                flags.forceImmediateWallpaper = true;
            }
        }

        for (auto it = pendingByScreen_.begin(); it != pendingByScreen_.end();) {
            if (!activeKeys.contains(it->first)) {
                it = pendingByScreen_.erase(it);
            } else {
                ++it;
            }
        }

        if (wpModeChanged) {
            staticWallpaperDirty_ = true;
        }
        if (forceImmediateWindow) {
            forceImmediateAllWindows_ = true;
        }
        if (forceImmediateWallpaper || wpModeChanged || wokeFromOff) {
            forceImmediateAllWallpapers_ = true;
        }

        request_ = request;
        ++requestGen_;
    }
    if (wakeEvent_) {
        ::SetEvent(wakeEvent_.Get());
    }
}

void ColorSampler::NotifyStaticWallpaperChanged() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        staticWallpaperDirty_ = true;
        forceImmediateAllWallpapers_ = true;
        ++requestGen_;
    }
    if (wakeEvent_) {
        ::SetEvent(wakeEvent_.Get());
    }
}

void ColorSampler::NotifyDisplayTopologyChanged() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        staticWallpaperDirty_ = true;
        forceImmediateAllWallpapers_ = true;
        forceImmediateAllWindows_ = true;
        topologyResetRequested_ = true;
        ++requestGen_;
    }
    if (wakeEvent_) {
        ::SetEvent(wakeEvent_.Get());
    }
}

void ColorSampler::NotifyVirtualDesktopChanged() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        staticWallpaperDirty_ = true;
        forceImmediateAllWallpapers_ = true;
        virtualDesktopChangedRequested_ = true;
        ++requestGen_;
    }
    if (wakeEvent_) {
        ::SetEvent(wakeEvent_.Get());
    }
}

void ColorSampler::WorkerMain(std::stop_token stopToken) {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (const winrt::hresult_error& ex) {
        LogError("ColorSampler", "winrt::init_apartment(MTA) failed: " + Logger::FormatHResult(ex.code()));
        return;
    }

    struct WinrtUninitGuard {
        ~WinrtUninitGuard() { winrt::uninit_apartment(); }
    } uninitGuard;

    ComPtr<IWICImagingFactory> wicFactory;
    const HRESULT hrWic = ::CoCreateInstance(
        CLSID_WICImagingFactory,
        nullptr,
        CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&wicFactory)
    );
    if (FAILED(hrWic)) {
        LogWarn("ColorSampler", "CoCreateInstance(CLSID_WICImagingFactory) failed: " + Logger::FormatHResult(hrWic));
    }

    PrintWindowCapturer printWinCapturer;
    WgcPersistentCapturer wgc;
    bool wgcReady = wgc.Initialize();
    LogInfo(
        "ColorSampler",
        std::string("ColorSampler MTA init complete: windowPrimary=PrintWindow(PW_RENDERFULLCONTENT), wgcPersistentReady=") +
            (wgcReady ? "YES" : "NO")
    );

    struct WindowSlotRuntime {
        bool hasPalette = false;
        WindowPalette current{};
        bool hasLastCandidate = false;
        WindowPalette lastCandidate{};
        std::uint64_t lastCandidateWindowId = 0;
        std::uint64_t pwFallbackWindowId = 0;
        WindowPaletteDebouncer debouncer;
        std::uint64_t lastFailedWindowId = 0;
        Clock::time_point nextSampleAt = Clock::now();
    };

    struct ScreenRuntime {
        bool hasWallpaper = false;
        WallpaperPalette currentWallpaper{};
        bool initializedWallpaperMode = false;
        bool lastDynamicMode = false;
        HWND boundDynamicRoot = nullptr;
        SampleRectI boundDynamicRootRect{};
        std::wstring cachedStaticPath;
        DESKTOP_WALLPAPER_POSITION cachedStaticPos = DWPOS_FILL;
        WallpaperSampleMode cachedWallpaperMode = WallpaperSampleMode::Taskbar;
        SampleRectI cachedTaskbarRect{};
        SampleRectI cachedMonitorRect{};
        SampleRectI cachedVirtualRect{};
        WindowSlotRuntime primarySlot{};
        WindowSlotRuntime secondarySlot{};
    };

    auto screenTag = [](const ScreenColorSamplerRequest& s) -> std::string {
        if (s.isPrimary) {
            return "Primary";
        }
        std::ostringstream oss;
        oss << "Secondary:0x" << std::hex << std::uppercase << s.taskbarKey;
        return oss.str();
    };

    std::unordered_map<std::uint64_t, ScreenRuntime> screenRuntimes;
    std::unordered_map<HWND, Clock::time_point> nextDynamicRootSampleAt;

    bool initializedModeDetect = false;
    auto nextModeDetectAt = Clock::now();

    std::vector<SamplePixel> pixelScratch;
    pixelScratch.reserve(1280);
    std::vector<WindowStripRow> rowScratch;
    rowScratch.reserve(68);

    while (!stopToken.stop_requested()) {
        ColorSamplerRequest req{};
        std::unordered_map<std::uint64_t, PendingScreenFlags> pendingFlags;
        bool immediateAllWin = false;
        bool immediateAllWp = false;
        bool staticDirty = false;
        bool topologyReset = false;
        bool virtualDesktopChanged = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            req = request_;
            pendingFlags = std::move(pendingByScreen_);
            pendingByScreen_.clear();
            immediateAllWin = forceImmediateAllWindows_;
            immediateAllWp = forceImmediateAllWallpapers_;
            staticDirty = staticWallpaperDirty_;
            topologyReset = topologyResetRequested_;
            virtualDesktopChanged = virtualDesktopChangedRequested_;
            forceImmediateAllWindows_ = false;
            forceImmediateAllWallpapers_ = false;
            staticWallpaperDirty_ = false;
            topologyResetRequested_ = false;
            virtualDesktopChangedRequested_ = false;
        }

        bool allScreensSuppressed = true;
        for (const auto& s : req.screens) {
            if (!s.isSuppressed) {
                allScreensSuppressed = false;
                break;
            }
        }

        // Completely sleep (0% CPU/GPU, 0 open WGC sessions) when preset mode, global sleep,
        // or all screens are suppressed.
        if (!req.liveEnabled || req.isSleeping || allScreensSuppressed) {
            wgc.CloseAll(req.liveEnabled ? "sleep" : "preset-mode");
            printWinCapturer.ReleaseBuffers();
            ::WaitForSingleObject(wakeEvent_.Get(), INFINITE);
            continue;
        }

        if (topologyReset) {
            LogInfo("ColorSampler", "Display topology / wake reset requested — resetting WGC streams & print buffers.");
            wgc.CloseAll("topology-reset");
            printWinCapturer.ReleaseBuffers();
            nextDynamicRootSampleAt.clear();
            wgcReady = wgc.RecoverIfDeviceLost();
            nextModeDetectAt = Clock::now();
        } else if (virtualDesktopChanged) {
            LogInfo("ColorSampler", "Virtual desktop geometry changed — refreshing wallpaper streams without disturbing active window samplers.");
            wgc.PruneWallpaperStreamsExcept({}, "virtual-desktop-changed");
            nextDynamicRootSampleAt.clear();
            nextModeDetectAt = Clock::now();
        }

        // Synchronize per-screen runtimes with active monitor list.
        std::unordered_set<std::uint64_t> activeScreenKeys;
        activeScreenKeys.reserve(req.screens.size());
        bool anyNewScreen = false;
        for (const auto& s : req.screens) {
            activeScreenKeys.insert(s.taskbarKey);
            if (!screenRuntimes.contains(s.taskbarKey)) {
                screenRuntimes.emplace(s.taskbarKey, ScreenRuntime{});
                anyNewScreen = true;
            }
            if (s.isSuppressed) {
                wgc.CloseWindowStreamsForScreen(s.taskbarKey, "screen-suppressed");
            }
        }
        for (auto it = screenRuntimes.begin(); it != screenRuntimes.end();) {
            if (!activeScreenKeys.contains(it->first)) {
                wgc.CloseWindowStreamsForScreen(it->first, "screen-removed");
                it = screenRuntimes.erase(it);
            } else {
                ++it;
            }
        }

        bool anyScreenImmediateWp = immediateAllWp || anyNewScreen;
        if (!anyScreenImmediateWp) {
            for (const auto& s : req.screens) {
                if (s.isSuppressed) {
                    continue;
                }
                const auto pfIt = pendingFlags.find(s.taskbarKey);
                if (pfIt != pendingFlags.end() && pfIt->second.forceImmediateWallpaper) {
                    anyScreenImmediateWp = true;
                    break;
                }
            }
        }

        const auto now = Clock::now();
        std::unordered_map<std::uint64_t, ScreenLiveColorUpdate> screenUpdates;
        auto markUpdate = [&](std::uint64_t key, const ScreenRuntime& rt, bool wpChg, bool winChg, bool secChg) {
            auto& u = screenUpdates[key];
            u.taskbarKey = key;
            u.hasWallpaperPalette = rt.hasWallpaper;
            u.wallpaperPalette = rt.currentWallpaper;
            u.hasWindowPalette = rt.primarySlot.hasPalette;
            u.windowPalette = rt.primarySlot.current;
            u.hasSecondaryWindowPalette = rt.secondarySlot.hasPalette;
            u.secondaryWindowPalette = rt.secondarySlot.current;
            u.wallpaperChanged = u.wallpaperChanged || wpChg;
            u.windowChanged = u.windowChanged || winChg;
            u.secondaryWindowChanged = u.secondaryWindowChanged || secChg;
        };

        // 1. Periodically detect dynamic wallpaper windows and bind each active screen independently
        if (!initializedModeDetect || anyScreenImmediateWp || now >= nextModeDetectAt) {
            const auto dynamicWindows = FindDynamicWallpaperWindows();
            std::unordered_set<HWND> activeDynamicRoots;

            for (const auto& s : req.screens) {
                if (s.isSuppressed) {
                    continue;
                }
                auto& rt = screenRuntimes[s.taskbarKey];
                const DynamicWallpaperWindow* matched = MatchDynamicWallpaperForMonitor(dynamicWindows, s.taskbarGeom);
                const HWND newRoot = (matched != nullptr) ? matched->rootHwnd : nullptr;
                const bool isDynamic = (newRoot != nullptr);
                if (isDynamic) {
                    activeDynamicRoots.insert(newRoot);
                    rt.boundDynamicRootRect = matched->rootRect;
                } else {
                    rt.boundDynamicRootRect = SampleRectI{};
                }

                if (!rt.initializedWallpaperMode || isDynamic != rt.lastDynamicMode || rt.boundDynamicRoot != newRoot) {
                    LogInfo(
                        "ColorSampler",
                        "[" + screenTag(s) + "] Wallpaper source mode: " +
                            (isDynamic
                                 ? ("DYNAMIC via persistent WGC root " + FormatHwnd(newRoot))
                                 : "STATIC via IDesktopWallpaper + WIC cache")
                    );
                    rt.lastDynamicMode = isDynamic;
                    rt.boundDynamicRoot = newRoot;
                    rt.initializedWallpaperMode = true;
                    pendingFlags[s.taskbarKey].forceImmediateWallpaper = true;
                }
            }

            wgc.PruneWallpaperStreamsExcept(activeDynamicRoots, "wallpaper-root-unused");
            for (auto it = nextDynamicRootSampleAt.begin(); it != nextDynamicRootSampleAt.end();) {
                if (!activeDynamicRoots.contains(it->first)) {
                    it = nextDynamicRootSampleAt.erase(it);
                } else {
                    ++it;
                }
            }

            initializedModeDetect = true;
            nextModeDetectAt = now + kWallpaperModeRedetectInterval;
        }

        // 2A. Dynamic wallpaper sampling (shared single WGC frame per unique rootHwnd, cropped per monitor ROI)
        if (wgcReady) {
            std::unordered_map<HWND, std::vector<const ScreenColorSamplerRequest*>> dynamicGroups;
            for (const auto& s : req.screens) {
                if (s.isSuppressed) {
                    continue;
                }
                const auto& rt = screenRuntimes[s.taskbarKey];
                if (rt.boundDynamicRoot != nullptr) {
                    dynamicGroups[rt.boundDynamicRoot].push_back(&s);
                }
            }

            for (const auto& [rootHwnd, groupScreens] : dynamicGroups) {
                auto dueIt = nextDynamicRootSampleAt.find(rootHwnd);
                bool groupDue = (dueIt == nextDynamicRootSampleAt.end()) || (now >= dueIt->second) || immediateAllWp;
                if (!groupDue) {
                    for (const auto* s : groupScreens) {
                        const auto pfIt = pendingFlags.find(s->taskbarKey);
                        if (pfIt != pendingFlags.end() && pfIt->second.forceImmediateWallpaper) {
                            groupDue = true;
                            break;
                        }
                    }
                }
                if (!groupDue) {
                    continue;
                }

                winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame{nullptr};
                std::string err;
                const auto grab = wgc.GrabFrameForKey(
                    MakeWallpaperStreamKey(rootHwnd),
                    "wallpaper",
                    rootHwnd,
                    frame,
                    err
                );

                if (grab == WgcPersistentStream::GrabResult::FreshFrame && frame) {
                    for (const auto* s : groupScreens) {
                        auto& rt = screenRuntimes[s->taskbarKey];
                        std::string roiErr;
                        const auto status = wgc.ReadRoiSamples(
                            frame,
                            [&rt, s, &req](UINT fw, UINT fh) {
                                return BuildWallpaperRoi(fw, fh, rt.boundDynamicRootRect, s->taskbarGeom, req.wallpaperSampleMode);
                            },
                            pixelScratch,
                            roiErr
                        );
                        if (status == CaptureStatus::Ok) {
                            const WallpaperPalette extracted = ExtractWallpaperPalette(pixelScratch, req.wallpaperSampleMode);
                            const float wpDelta = rt.hasWallpaper ? WallpaperPaletteMaxDelta(extracted, rt.currentWallpaper) : 1.0f;
                            if (!rt.hasWallpaper || wpDelta >= 0.008f) {
                                const bool significantLog = !rt.hasWallpaper || wpDelta >= 0.045f;
                                rt.currentWallpaper = extracted;
                                rt.hasWallpaper = true;
                                markUpdate(s->taskbarKey, rt, true, false, false);
                                if (significantLog) {
                                    LogDebug(
                                        "ColorSampler",
                                        "[" + screenTag(*s) + "] Dynamic wallpaper palette updated: deep=" + FormatRgb(extracted.deep) +
                                            " blue=" + FormatRgb(extracted.blue) +
                                            " sky=" + FormatRgb(extracted.skyMist) +
                                            " lav=" + FormatRgb(extracted.lavender) +
                                            " peach=" + FormatRgb(extracted.peach)
                                    );
                                }
                            }
                        } else if (status != CaptureStatus::Unchanged) {
                            LogWarn("ColorSampler", "[" + screenTag(*s) + "] Dynamic wallpaper ROI read failed: " + roiErr);
                        }
                    }
                    frame.Close();
                } else if (grab == WgcPersistentStream::GrabResult::Unchanged) {
                    // Dynamic wallpaper did not present a new frame since last poll; keep existing palettes quietly.
                } else {
                    LogWarn("ColorSampler", "Dynamic wallpaper WGC grab failed (" + FormatHwnd(rootHwnd) + "): " + err);
                    wgcReady = wgc.RecoverIfDeviceLost();
                    nextModeDetectAt = now;
                }

                nextDynamicRootSampleAt[rootHwnd] = Clock::now() + kDynamicWallpaperInterval;
            }
        }

        // 2B. Static wallpaper sampling (per-monitor IDesktopWallpaper + WIC cache; 0 ongoing GPU cost)
        const SampleRectI virtualDesktopRect = ComputeVirtualDesktopRect(req.screens);
        bool anyStaticNeedsCheck = false;
        for (const auto& s : req.screens) {
            if (s.isSuppressed) {
                continue;
            }
            const auto& rt = screenRuntimes[s.taskbarKey];
            if (rt.boundDynamicRoot != nullptr && wgcReady) {
                continue;
            }
            const auto pfIt = pendingFlags.find(s.taskbarKey);
            const bool screenImmediateWp = immediateAllWp || (pfIt != pendingFlags.end() && pfIt->second.forceImmediateWallpaper);
            const SampleRectI tbRect = ToSampleRect(s.taskbarGeom.taskbarRect);
            const SampleRectI monRect = ToSampleRect(s.taskbarGeom.monitorRect);
            const bool geomChanged =
                !SampleRectsEqual(rt.cachedTaskbarRect, tbRect) ||
                !SampleRectsEqual(rt.cachedMonitorRect, monRect) ||
                (rt.cachedStaticPos == DWPOS_SPAN && !SampleRectsEqual(rt.cachedVirtualRect, virtualDesktopRect));
            if (!rt.hasWallpaper || staticDirty || screenImmediateWp || rt.cachedWallpaperMode != req.wallpaperSampleMode || geomChanged) {
                anyStaticNeedsCheck = true;
                break;
            }
        }

        if (anyStaticNeedsCheck) {
            const StaticWallpaperSnapshot wpSnap = QueryAllStaticWallpapers();
            for (const auto& s : req.screens) {
                if (s.isSuppressed) {
                    continue;
                }
                auto& rt = screenRuntimes[s.taskbarKey];
                if (rt.boundDynamicRoot != nullptr && wgcReady) {
                    continue;
                }
                const SampleRectI tbRect = ToSampleRect(s.taskbarGeom.taskbarRect);
                const SampleRectI monRect = ToSampleRect(s.taskbarGeom.monitorRect);
                const StaticWallpaperInfo wpInfo = ResolveStaticWallpaperForMonitor(wpSnap, monRect);
                const bool geomChanged =
                    !SampleRectsEqual(rt.cachedTaskbarRect, tbRect) ||
                    !SampleRectsEqual(rt.cachedMonitorRect, monRect) ||
                    (wpInfo.position == DWPOS_SPAN && !SampleRectsEqual(rt.cachedVirtualRect, virtualDesktopRect));
                const bool needDecode =
                    !rt.hasWallpaper ||
                    staticDirty ||
                    wpInfo.path != rt.cachedStaticPath ||
                    wpInfo.position != rt.cachedStaticPos ||
                    req.wallpaperSampleMode != rt.cachedWallpaperMode ||
                    geomChanged;

                if (needDecode) {
                    std::string err;
                    if (SampleStaticWallpaperWithWic(
                            wicFactory.Get(),
                            wpInfo,
                            s.taskbarGeom,
                            virtualDesktopRect,
                            req.wallpaperSampleMode,
                            pixelScratch,
                            err)) {
                        const WallpaperPalette extracted = ExtractWallpaperPalette(pixelScratch, req.wallpaperSampleMode);
                        rt.cachedStaticPath = wpInfo.path;
                        rt.cachedStaticPos = wpInfo.position;
                        rt.cachedWallpaperMode = req.wallpaperSampleMode;
                        rt.cachedTaskbarRect = tbRect;
                        rt.cachedMonitorRect = monRect;
                        rt.cachedVirtualRect = virtualDesktopRect;
                        if (!rt.hasWallpaper || WallpaperPaletteMaxDelta(extracted, rt.currentWallpaper) >= 0.004f) {
                            rt.currentWallpaper = extracted;
                            rt.hasWallpaper = true;
                            markUpdate(s.taskbarKey, rt, true, false, false);
                            LogDebug(
                                "ColorSampler",
                                "[" + screenTag(s) + "] Static wallpaper palette updated: deep=" + FormatRgb(extracted.deep) +
                                    " blue=" + FormatRgb(extracted.blue) +
                                    " sky=" + FormatRgb(extracted.skyMist) +
                                    " lav=" + FormatRgb(extracted.lavender) +
                                    " peach=" + FormatRgb(extracted.peach)
                            );
                        }
                    } else {
                        LogWarn("ColorSampler", "[" + screenTag(s) + "] Static wallpaper WIC sample failed: " + err);
                    }
                }
            }
        }

        // 3. Per-screen active window sampling (PrintWindow primary + per-screen persistent WGC fallback)
        auto sampleWindowSlot = [&](
            const ScreenColorSamplerRequest& s,
            const ScreenRuntime& rt,
            const PigmentTargetWindow& target,
            WindowSlotRuntime& slot,
            bool isSecondary,
            bool immediate,
            bool agile,
            const char* slotTag,
            bool& outChanged
        ) {
            slot.debouncer.SetLevel(req.colorDebounceLevel);
            const DebounceProfile debounceProfile = slot.debouncer.Profile();
            const WgcStreamKey wgcKey = MakeWindowStreamKey(s.taskbarKey, isSecondary);

            if (target.id == 0) {
                slot.lastFailedWindowId = 0;
                slot.pwFallbackWindowId = 0;
                slot.hasLastCandidate = false;
                slot.lastCandidateWindowId = 0;
                wgc.CloseKey(wgcKey, "no-target-window");
                return;
            }
            if (!immediate && now < slot.nextSampleAt) {
                return;
            }

            if (slot.pwFallbackWindowId != 0 && slot.pwFallbackWindowId != target.id) {
                slot.pwFallbackWindowId = 0;
                wgc.CloseKey(wgcKey, "target-changed-back-to-printwindow");
            }

            const HWND targetHwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(target.id));
            const std::string fullTag = screenTag(s) + "/" + slotTag;
            std::string err;
            CaptureStatus status = CaptureStatus::Failed;
            WindowPalette candidate{};
            std::string modeTag;
            std::string backendTag;

            auto captureWithPrintWindow = [&]() -> CaptureStatus {
                if (target.isDippedSmallWindow) {
                    const CaptureStatus st = printWinCapturer.CaptureRegion(
                        targetHwnd,
                        [&s, &target](UINT fw, UINT fh) {
                            return BuildWindowRoi(fw, fh, target, s.taskbarGeom);
                        },
                        pixelScratch,
                        err
                    );
                    if (st == CaptureStatus::Ok) {
                        candidate = ExtractWindowPalette(pixelScratch, rt.currentWallpaper);
                        modeTag = " [dipped-slice]";
                        backendTag = "PW";
                    }
                    return st;
                }

                const int scaledBorderStartPx = ScaleWindowBorderStartPx(
                    req.windowBorderStartPx,
                    s.taskbarGeom.dpiScale
                );
                const int maxBorderScanPx = std::clamp(
                    static_cast<int>(std::lround(10.0f * std::max(1.0f, s.taskbarGeom.dpiScale))),
                    10,
                    20
                );
                const int denseRows = scaledBorderStartPx + maxBorderScanPx + 6;
                const CaptureStatus st = printWinCapturer.CaptureWindowRows(
                    targetHwnd,
                    [&s](UINT fw, UINT fh) {
                        return BuildWindowAdaptiveStripRoi(fw, fh, s.taskbarGeom);
                    },
                    denseRows,
                    rowScratch,
                    err
                );
                if (st == CaptureStatus::Ok) {
                    const auto adaptive = ExtractWindowPaletteAdaptive(
                        rowScratch,
                        rt.currentWallpaper,
                        req.windowSampleMode,
                        scaledBorderStartPx,
                        maxBorderScanPx
                    );
                    candidate = adaptive.palette;
                    const char* modeName = (req.windowSampleMode == WindowSampleMode::EdgeOnly) ? "edge" : "hybrid";
                    if (adaptive.detectedDistinctBorder) {
                        modeTag = " [adaptive:" + std::string(modeName) +
                                  " start=" + std::to_string(scaledBorderStartPx) +
                                  "px border=" + std::to_string(adaptive.detectedBorderHeightPx) + "px]";
                    } else {
                        modeTag = " [adaptive:" + std::string(modeName) +
                                  " start=" + std::to_string(scaledBorderStartPx) + "px uniform]";
                    }
                    backendTag = "PW";
                }
                return st;
            };

            auto captureWithWgcFallback = [&]() -> CaptureStatus {
                if (!wgcReady) {
                    return CaptureStatus::Failed;
                }
                if (target.isDippedSmallWindow) {
                    const CaptureStatus st = wgc.CaptureRegion(
                        wgcKey,
                        fullTag.c_str(),
                        targetHwnd,
                        [&s, &target](UINT fw, UINT fh) {
                            return BuildWindowRoi(fw, fh, target, s.taskbarGeom);
                        },
                        pixelScratch,
                        err
                    );
                    if (st == CaptureStatus::Ok) {
                        candidate = ExtractWindowPalette(pixelScratch, rt.currentWallpaper);
                        modeTag = " [dipped-slice]";
                        backendTag = "WGC-Persistent";
                    }
                    return st;
                }

                const int scaledBorderStartPx = ScaleWindowBorderStartPx(
                    req.windowBorderStartPx,
                    s.taskbarGeom.dpiScale
                );
                const int maxBorderScanPx = std::clamp(
                    static_cast<int>(std::lround(10.0f * std::max(1.0f, s.taskbarGeom.dpiScale))),
                    10,
                    20
                );
                const int denseRows = scaledBorderStartPx + maxBorderScanPx + 6;
                const CaptureStatus st = wgc.CaptureWindowRows(
                    wgcKey,
                    fullTag.c_str(),
                    targetHwnd,
                    [&s](UINT fw, UINT fh) {
                        return BuildWindowAdaptiveStripRoi(fw, fh, s.taskbarGeom);
                    },
                    denseRows,
                    rowScratch,
                    err
                );
                if (st == CaptureStatus::Ok) {
                    const auto adaptive = ExtractWindowPaletteAdaptive(
                        rowScratch,
                        rt.currentWallpaper,
                        req.windowSampleMode,
                        scaledBorderStartPx,
                        maxBorderScanPx
                    );
                    candidate = adaptive.palette;
                    const char* modeName = (req.windowSampleMode == WindowSampleMode::EdgeOnly) ? "edge" : "hybrid";
                    if (adaptive.detectedDistinctBorder) {
                        modeTag = " [adaptive:" + std::string(modeName) +
                                  " start=" + std::to_string(scaledBorderStartPx) +
                                  "px border=" + std::to_string(adaptive.detectedBorderHeightPx) + "px]";
                    } else {
                        modeTag = " [adaptive:" + std::string(modeName) +
                                  " start=" + std::to_string(scaledBorderStartPx) + "px uniform]";
                    }
                    backendTag = "WGC-Persistent";
                }
                return st;
            };

            if (slot.pwFallbackWindowId == target.id) {
                status = captureWithWgcFallback();
            } else {
                status = captureWithPrintWindow();
                if (status != CaptureStatus::Ok && wgcReady) {
                    const std::string pwErr = err;
                    status = captureWithWgcFallback();
                    if (status == CaptureStatus::Ok || status == CaptureStatus::Unchanged) {
                        slot.pwFallbackWindowId = target.id;
                        LogDebug(
                            "ColorSampler",
                            "Window [" + fullTag + "] " + FormatHwnd(targetHwnd) +
                                " switched to persistent WGC fallback (PrintWindow: " + pwErr + ")."
                        );
                    }
                }
            }

            if (status == CaptureStatus::Unchanged) {
                if (slot.debouncer.HasPending() && slot.hasLastCandidate && slot.lastCandidateWindowId == target.id) {
                    const DebounceOutcome outcome = slot.debouncer.Observe(target.id, slot.lastCandidate, agile);
                    if (outcome.shouldCommit) {
                        slot.current = outcome.committedPalette;
                        slot.hasPalette = true;
                        outChanged = true;
                        LogDebug(
                            "ColorSampler",
                            "Committed live window palette [" + fullTag + "|WGC-Persistent] for " +
                                FormatHwnd(targetHwnd) + " [confirmed-static]: win=" + FormatRgb(slot.current.winRgb) +
                                " mid=" + FormatRgb(slot.current.midRgb) +
                                " (dE=" + std::to_string(outcome.deltaE).substr(0, 5) +
                                " lvl=" + std::to_string(req.colorDebounceLevel) + ")"
                        );
                    }
                }
                const int intervalMs = slot.debouncer.HasPending()
                    ? debounceProfile.pendingConfirmIntervalMs
                    : debounceProfile.recheckIntervalMs;
                slot.nextSampleAt = Clock::now() + std::chrono::milliseconds(intervalMs);
                return;
            }

            if (status == CaptureStatus::Ok) {
                slot.lastFailedWindowId = 0;
                slot.hasLastCandidate = true;
                slot.lastCandidate = candidate;
                slot.lastCandidateWindowId = target.id;
            } else {
                if (slot.lastFailedWindowId != target.id) {
                    slot.lastFailedWindowId = target.id;
                    LogWarn(
                        "ColorSampler",
                        "Window [" + fullTag + "] " + FormatHwnd(targetHwnd) +
                            " unreadable (" + err + "); degrading gracefully to screen wallpaper-harmonized palette."
                    );
                }
                candidate = MakeWallpaperFallbackWindowPalette(rt.currentWallpaper);
                modeTag = " [fallback]";
                backendTag = "Fallback";
            }

            const DebounceOutcome outcome = slot.debouncer.Observe(target.id, candidate, agile);
            if (outcome.shouldCommit) {
                slot.current = outcome.committedPalette;
                slot.hasPalette = true;
                outChanged = true;
                LogDebug(
                    "ColorSampler",
                    "Committed live window palette [" + fullTag + "|" + backendTag + "] for " +
                        FormatHwnd(targetHwnd) + modeTag +
                        ": win=" + FormatRgb(slot.current.winRgb) +
                        " mid=" + FormatRgb(slot.current.midRgb) +
                        " (dE=" + std::to_string(outcome.deltaE).substr(0, 5) +
                        " lvl=" + std::to_string(req.colorDebounceLevel) + ")"
                );
            }

            const int intervalMs = slot.debouncer.HasPending()
                ? debounceProfile.pendingConfirmIntervalMs
                : debounceProfile.recheckIntervalMs;
            slot.nextSampleAt = Clock::now() + std::chrono::milliseconds(intervalMs);
        };

        for (const auto& s : req.screens) {
            if (s.isSuppressed) {
                continue;
            }
            auto& rt = screenRuntimes[s.taskbarKey];
            const auto pfIt = pendingFlags.find(s.taskbarKey);
            const PendingScreenFlags pf = (pfIt != pendingFlags.end()) ? pfIt->second : PendingScreenFlags{};

            bool winChanged = false;
            bool secChanged = false;
            sampleWindowSlot(
                s,
                rt,
                s.primaryWindow,
                rt.primarySlot,
                false,
                immediateAllWin || pf.forceImmediateWindow,
                pf.agileWindowCommit,
                "primary",
                winChanged
            );
            sampleWindowSlot(
                s,
                rt,
                s.secondaryWindow,
                rt.secondarySlot,
                true,
                immediateAllWin || pf.forceImmediateSecondary,
                pf.agileSecondaryCommit,
                "secondary",
                secChanged
            );
            if (winChanged || secChanged) {
                markUpdate(s.taskbarKey, rt, false, winChanged, secChanged);
            }
        }

        if (!screenUpdates.empty() && onUpdate_) {
            LiveColorUpdate update{};
            update.screens.reserve(screenUpdates.size());
            for (auto& [key, scUpdate] : screenUpdates) {
                (void)key;
                update.screens.push_back(std::move(scUpdate));
            }
            onUpdate_(update);
        }

        // Compute sleep duration until next scheduled sample across all active monitors without busy waiting
        const auto afterNow = Clock::now();
        auto nextDue = nextModeDetectAt;
        for (const auto& [rootHwnd, dueAt] : nextDynamicRootSampleAt) {
            (void)rootHwnd;
            nextDue = std::min(nextDue, dueAt);
        }
        for (const auto& s : req.screens) {
            if (s.isSuppressed) {
                continue;
            }
            const auto& rt = screenRuntimes[s.taskbarKey];
            if (s.primaryWindow.id != 0) {
                nextDue = std::min(nextDue, rt.primarySlot.nextSampleAt);
            }
            if (s.secondaryWindow.id != 0) {
                nextDue = std::min(nextDue, rt.secondarySlot.nextSampleAt);
            }
        }

        DWORD waitMs = 50;
        if (nextDue > afterNow) {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(nextDue - afterNow).count();
            waitMs = static_cast<DWORD>(std::clamp<long long>(ms, 50, 5000));
        }

        ::WaitForSingleObject(wakeEvent_.Get(), waitMs);
    }
}

} // namespace tintide::sensors
