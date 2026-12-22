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
#include <sstream>
#include <string>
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

constexpr float kAboveTaskbarHeightRatio = 0.65f;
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

// Finds a live dynamic wallpaper capture root HWND (compatible with Build 26300 where
// WorkerW + WPEDesktopDX11Window are WS_CHILD inside top-level Progman, as well as legacy top-level WorkerW).
HWND FindDynamicWallpaperCaptureRoot() {
    struct SearchCtx {
        HWND foundChild = nullptr;
    };
    SearchCtx ctx{};

    auto inspectTree = [&](HWND root) {
        if (root == nullptr || ctx.foundChild != nullptr) {
            return;
        }
        ::EnumChildWindows(
            root,
            [](HWND child, LPARAM lParam) -> BOOL {
                auto* sc = reinterpret_cast<SearchCtx*>(lParam);
                if (!::IsWindowVisible(child)) {
                    return TRUE;
                }
                DWORD pid = 0;
                ::GetWindowThreadProcessId(child, &pid);
                const std::string procLower = ToLowerAscii(GetProcessBaseNameUtf8(pid));
                if (!IsDynamicWallpaperProcess(procLower)) {
                    return TRUE;
                }
                RECT rc{};
                if (::GetWindowRect(child, &rc) && (rc.right - rc.left) >= 320 && (rc.bottom - rc.top) >= 200) {
                    sc->foundChild = child;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx)
        );
    };

    if (HWND progman = ::FindWindowW(L"Progman", nullptr)) {
        inspectTree(progman);
    }

    if (ctx.foundChild == nullptr) {
        struct TopCtx {
            HWND found = nullptr;
        };
        TopCtx topCtx{};
        ::EnumWindows(
            [](HWND hwnd, LPARAM lParam) -> BOOL {
                auto* tc = reinterpret_cast<TopCtx*>(lParam);
                if (!::IsWindowVisible(hwnd)) {
                    return TRUE;
                }
                const std::string cls = GetWindowClassNameUtf8(hwnd);
                if (cls == "WorkerW") {
                    // Check children of top-level WorkerW (legacy Win10/Win11 23H2 layout)
                    struct ChildCheck {
                        HWND found = nullptr;
                    } cc{};
                    ::EnumChildWindows(
                        hwnd,
                        [](HWND child, LPARAM lp) -> BOOL {
                            auto* c = reinterpret_cast<ChildCheck*>(lp);
                            if (!::IsWindowVisible(child)) {
                                return TRUE;
                            }
                            DWORD pid = 0;
                            ::GetWindowThreadProcessId(child, &pid);
                            if (IsDynamicWallpaperProcess(ToLowerAscii(GetProcessBaseNameUtf8(pid)))) {
                                RECT rc{};
                                if (::GetWindowRect(child, &rc) && (rc.right - rc.left) >= 320 && (rc.bottom - rc.top) >= 200) {
                                    c->found = child;
                                    return FALSE;
                                }
                            }
                            return TRUE;
                        },
                        reinterpret_cast<LPARAM>(&cc)
                    );
                    if (cc.found != nullptr) {
                        tc->found = cc.found;
                        return FALSE;
                    }
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&topCtx)
        );
        ctx.foundChild = topCtx.found;
    }

    if (ctx.foundChild == nullptr) {
        return nullptr;
    }

    // WGC CreateForWindow requires a top-level HWND (on Build 26300 this resolves cleanly to Progman).
    HWND rootHwnd = ::GetAncestor(ctx.foundChild, GA_ROOT);
    return (rootHwnd != nullptr) ? rootHwnd : ctx.foundChild;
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

struct StaticWallpaperInfo {
    std::wstring path;
    DESKTOP_WALLPAPER_POSITION position = DWPOS_FILL;
    bool hasSolidColor = false;
    RgbColor solidColor{};
};

StaticWallpaperInfo QueryStaticWallpaperInfo() {
    StaticWallpaperInfo info{};

    ComPtr<IDesktopWallpaper> desktopWallpaper;
    if (SUCCEEDED(::CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&desktopWallpaper))) &&
        desktopWallpaper) {
        UINT count = 0;
        if (SUCCEEDED(desktopWallpaper->GetMonitorDevicePathCount(&count)) && count > 0) {
            LPWSTR monIdRaw = nullptr;
            if (SUCCEEDED(desktopWallpaper->GetMonitorDevicePathAt(0, &monIdRaw)) && monIdRaw != nullptr) {
                const std::wstring monId(monIdRaw);
                ::CoTaskMemFree(monIdRaw);

                LPWSTR wpRaw = nullptr;
                if (SUCCEEDED(desktopWallpaper->GetWallpaper(monId.c_str(), &wpRaw)) && wpRaw != nullptr) {
                    info.path = wpRaw;
                    ::CoTaskMemFree(wpRaw);
                }
            }
        }
        DESKTOP_WALLPAPER_POSITION pos = DWPOS_FILL;
        if (SUCCEEDED(desktopWallpaper->GetPosition(&pos))) {
            info.position = pos;
        }
        COLORREF bg = 0;
        if (SUCCEEDED(desktopWallpaper->GetBackgroundColor(&bg))) {
            info.hasSolidColor = true;
            info.solidColor = RgbColor{
                static_cast<float>(GetRValue(bg)) / 255.0f,
                static_cast<float>(GetGValue(bg)) / 255.0f,
                static_cast<float>(GetBValue(bg)) / 255.0f
            };
        }
    }

    if (info.path.empty()) {
        wchar_t spiBuf[MAX_PATH * 2]{};
        if (::SystemParametersInfoW(SPI_GETDESKWALLPAPER, static_cast<UINT>(std::size(spiBuf)), spiBuf, 0)) {
            info.path = spiBuf;
        }
    }

    return info;
}

bool SampleStaticWallpaperWithWic(
    IWICImagingFactory* wicFactory,
    const StaticWallpaperInfo& wpInfo,
    const TaskbarGeometry& geom,
    bool sampleAboveTaskbar,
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

    const float monW = static_cast<float>(std::max<std::int32_t>(1, geom.monitorRect.Width()));
    const float monH = static_cast<float>(std::max<std::int32_t>(1, geom.monitorRect.Height()));
    const float tbH = static_cast<float>(std::max<std::int32_t>(1, geom.taskbarRect.Height()));

    const float tbTopNorm = std::clamp(
        static_cast<float>(geom.taskbarRect.top - geom.monitorRect.top) / monH,
        0.0f,
        1.0f
    );
    const float tbBottomNorm = std::clamp(
        static_cast<float>(geom.taskbarRect.bottom - geom.monitorRect.top) / monH,
        tbTopNorm,
        1.0f
    );
    const float aboveSpanNorm = sampleAboveTaskbar ? ((tbH * kAboveTaskbarHeightRatio) / monH) : 0.0f;
    const float sampleTopNorm = std::clamp(tbTopNorm - aboveSpanNorm, 0.0f, tbBottomNorm);

    // Map monitor [0..1]x[0..1] into image coordinates honoring Fill/Stretch aspect crop
    float cropX0 = 0.0f;
    float cropY0 = 0.0f;
    float cropW = static_cast<float>(imgW);
    float cropH = static_cast<float>(imgH);
    if (wpInfo.position == DWPOS_FILL || wpInfo.position == DWPOS_SPAN) {
        const float imgAspect = static_cast<float>(imgW) / static_cast<float>(imgH);
        const float monAspect = monW / monH;
        if (imgAspect > monAspect) {
            cropW = static_cast<float>(imgH) * monAspect;
            cropX0 = 0.5f * (static_cast<float>(imgW) - cropW);
        } else if (imgAspect < monAspect) {
            cropH = static_cast<float>(imgW) / monAspect;
            cropY0 = 0.5f * (static_cast<float>(imgH) - cropH);
        }
    }

    const INT srcX = std::clamp(static_cast<INT>(std::floor(cropX0)), 0, static_cast<INT>(imgW) - 1);
    const INT srcW = std::clamp(static_cast<INT>(std::ceil(cropW)), 1, static_cast<INT>(imgW) - srcX);
    const INT srcY = std::clamp(static_cast<INT>(std::floor(cropY0 + sampleTopNorm * cropH)), 0, static_cast<INT>(imgH) - 1);
    const INT srcYEnd = std::clamp(static_cast<INT>(std::ceil(cropY0 + tbBottomNorm * cropH)), srcY + 1, static_cast<INT>(imgH));
    const INT srcH = std::max<INT>(1, srcYEnd - srcY);
    const INT tbTopInSrc = std::clamp(static_cast<INT>(std::floor(cropY0 + tbTopNorm * cropH)) - srcY, 0, srcH);

    const UINT stride = static_cast<UINT>(srcW) * 4u;
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(stride) * static_cast<std::size_t>(srcH));

    WICRect wicRect{srcX, srcY, srcW, srcH};
    hr = converter->CopyPixels(&wicRect, stride, static_cast<UINT>(buf.size()), buf.data());
    if (FAILED(hr)) {
        outError = "WIC CopyPixels failed: " + Logger::FormatHResult(hr);
        return false;
    }

    const INT stepX = std::max<INT>(1, srcW / 64);
    const INT stepY = std::max<INT>(1, srcH / 18);
    outPixels.reserve(1280);
    for (INT y = 0; y < srcH; y += stepY) {
        const bool insideTaskbar = (y >= tbTopInSrc);
        const float weight = insideTaskbar ? kTaskbarInsideWeight : kAboveTaskbarWeight;
        const std::uint8_t* row = buf.data() + static_cast<std::size_t>(y) * stride;
        for (INT x = 0; x < srcW; x += stepX) {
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
    UINT taskbarSplitY = 0; // For wallpaper weighting: y >= taskbarSplitY uses kTaskbarInsideWeight
    bool useSplitWeighting = false;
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

        std::uint64_t totalSamples = 0;
        std::uint64_t sentinelSamples = 0;
        std::uint64_t zeroBgraSamples = 0;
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
                const std::uint8_t b = static_cast<std::uint8_t>(bgra & 0xFFu);
                const std::uint8_t g = static_cast<std::uint8_t>((bgra >> 8u) & 0xFFu);
                const std::uint8_t r = static_cast<std::uint8_t>((bgra >> 16u) & 0xFFu);
                outPixels.push_back(SamplePixel{
                    static_cast<float>(r) / 255.0f,
                    static_cast<float>(g) / 255.0f,
                    static_cast<float>(b) / 255.0f,
                    weight
                });
            }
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

        std::uint64_t totalSamples = 0;
        std::uint64_t sentinelSamples = 0;
        std::uint64_t zeroBgraSamples = 0;
        const auto* basePixels = static_cast<const std::uint32_t*>(dibBits_);

        // Iterate bottom-up so distFromBottomPx = 0 is the physical bottommost visible window row.
        for (UINT dist = 0; dist < roiH; ++dist) {
            if (static_cast<int>(dist) > denseBottomRows && (dist % 2u) != 0u) {
                continue;
            }
            const UINT visibleY = prep.roi.top + ((roiH - 1u) - dist);
            const UINT dibY = prep.cropTop + visibleY;
            const std::uint32_t* rowPtr = basePixels + static_cast<std::size_t>(dibY) * static_cast<std::size_t>(dibW_);

            WindowStripRow rowOut{};
            rowOut.distFromBottomPx = static_cast<int>(dist);
            rowOut.pixels.reserve(52);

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

enum class WgcStreamSlot : std::size_t {
    Wallpaper = 0,
    PrimaryWindow = 1,
    SecondaryWindow = 2,
    Count = 3
};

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

// Persistent multi-slot borderless WGC capturer (one reusable stream per role: wallpaper / primary / secondary).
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

    void CloseSlot(WgcStreamSlot slot, const char* reason) noexcept {
        streams_[static_cast<std::size_t>(slot)].Close(reason);
    }

    void CloseAll(const char* reason) noexcept {
        for (auto& s : streams_) {
            s.Close(reason);
        }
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

    template <typename RoiBuilderFn>
    CaptureStatus CaptureRegion(
        WgcStreamSlot slot,
        const char* slotTag,
        HWND targetHwnd,
        RoiBuilderFn&& buildRoi,
        std::vector<SamplePixel>& outPixels,
        std::string& outError
    ) {
        outPixels.clear();
        if (!IsReady() || targetHwnd == nullptr || !::IsWindow(targetHwnd)) {
            CloseSlot(slot, "not-ready");
            outError = "WGC not ready or invalid HWND";
            return CaptureStatus::Failed;
        }

        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame capturedFrame{nullptr};
        const auto grab = streams_[static_cast<std::size_t>(slot)].GrabFrame(
            winrtDevice_,
            borderApiPresent_,
            loggedBorderWarn_,
            targetHwnd,
            slotTag,
            capturedFrame,
            outError
        );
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
        WgcStreamSlot slot,
        const char* slotTag,
        HWND targetHwnd,
        RoiBuilderFn&& buildRoi,
        int denseBottomRows,
        std::vector<WindowStripRow>& outRows,
        std::string& outError
    ) {
        outRows.clear();
        if (!IsReady() || targetHwnd == nullptr || !::IsWindow(targetHwnd)) {
            CloseSlot(slot, "not-ready");
            outError = "WGC not ready or invalid HWND";
            return CaptureStatus::Failed;
        }

        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame capturedFrame{nullptr};
        const auto grab = streams_[static_cast<std::size_t>(slot)].GrabFrame(
            winrtDevice_,
            borderApiPresent_,
            loggedBorderWarn_,
            targetHwnd,
            slotTag,
            capturedFrame,
            outError
        );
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

private:
    template <typename RoiBuilderFn>
    CaptureStatus ReadRoiSamples(
        const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame,
        RoiBuilderFn&& buildRoi,
        std::vector<SamplePixel>& outPixels,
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

        const UINT stepX = std::max<UINT>(1u, roiW / 56u);
        const UINT stepY = std::max<UINT>(1u, roiH / 16u);
        outPixels.reserve(1024);

        std::uint64_t totalSamples = 0;
        std::uint64_t zeroAlphaAndZeroRgb = 0;
        const auto* basePtr = static_cast<const std::uint8_t*>(mapped.pData);

        for (UINT y = 0; y < roiH; y += stepY) {
            const UINT absY = roi.top + y;
            const float weight = (roi.useSplitWeighting && absY >= roi.taskbarSplitY)
                ? kTaskbarInsideWeight
                : kAboveTaskbarWeight;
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

        // Iterate bottom-up so distFromBottomPx = 0 is the physical bottommost window row.
        for (UINT dist = 0; dist < roiH; ++dist) {
            if (static_cast<int>(dist) > denseBottomRows && (dist % 2u) != 0u) {
                continue;
            }
            const UINT y = (roiH - 1u) - dist;
            const auto* rowPtr = basePtr + static_cast<std::size_t>(y) * mapped.RowPitch;

            WindowStripRow rowOut{};
            rowOut.distFromBottomPx = static_cast<int>(dist);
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
                rowOut.pixels.push_back(SamplePixel{
                    static_cast<float>(r) / 255.0f,
                    static_cast<float>(g) / 255.0f,
                    static_cast<float>(b) / 255.0f,
                    1.0f
                });
            }

            if (!rowOut.pixels.empty()) {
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
    std::array<WgcPersistentStream, static_cast<std::size_t>(WgcStreamSlot::Count)> streams_;
};

RoiRectPx BuildWallpaperRoi(
    UINT frameW,
    UINT frameH,
    const TaskbarGeometry& geom,
    bool sampleAboveTaskbar
) noexcept {
    RoiRectPx roi{};
    const std::int32_t monH = std::max<std::int32_t>(1, geom.monitorRect.Height());
    const std::int32_t tbTopRel = std::clamp(geom.taskbarRect.top - geom.monitorRect.top, 0, monH - 1);
    const std::int32_t tbBotRel = std::clamp(geom.taskbarRect.bottom - geom.monitorRect.top, tbTopRel + 1, monH);
    const std::int32_t tbH = std::max<std::int32_t>(1, tbBotRel - tbTopRel);
    const std::int32_t abovePx = sampleAboveTaskbar
        ? static_cast<std::int32_t>(std::lround(static_cast<float>(tbH) * kAboveTaskbarHeightRatio))
        : 0;
    const std::int32_t topRel = std::max<std::int32_t>(0, tbTopRel - abovePx);

    const float scaleY = static_cast<float>(frameH) / static_cast<float>(monH);
    roi.left = 0;
    roi.right = frameW;
    roi.top = static_cast<UINT>(std::clamp(static_cast<int>(std::floor(static_cast<float>(topRel) * scaleY)), 0, static_cast<int>(frameH) - 1));
    roi.bottom = static_cast<UINT>(std::clamp(static_cast<int>(std::ceil(static_cast<float>(tbBotRel) * scaleY)), static_cast<int>(roi.top) + 1, static_cast<int>(frameH)));
    roi.taskbarSplitY = static_cast<UINT>(std::clamp(static_cast<int>(std::floor(static_cast<float>(tbTopRel) * scaleY)), static_cast<int>(roi.top), static_cast<int>(roi.bottom)));
    roi.useSplitWeighting = sampleAboveTaskbar;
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
        const bool aboveChanged = (request_.sampleAboveTaskbar != request.sampleAboveTaskbar);
        const bool winSamplingChanged =
            (request_.windowSampleMode != request.windowSampleMode) ||
            (request_.windowBorderStartPx != request.windowBorderStartPx) ||
            (request_.colorDebounceLevel != request.colorDebounceLevel);
        const bool targetChanged = (request_.primaryWindow.id != request.primaryWindow.id) ||
                                   (request_.primaryWindow.isDippedSmallWindow != request.primaryWindow.isDippedSmallWindow);
        const bool secondaryChanged =
            (request_.secondaryWindow.id != request.secondaryWindow.id) ||
            (request_.secondaryWindow.isDippedSmallWindow != request.secondaryWindow.isDippedSmallWindow);
        const bool dipMoved = request.primaryWindow.isDippedSmallWindow &&
                              (std::abs(request_.primaryWindow.bounds.bottom - request.primaryWindow.bounds.bottom) >= 6 ||
                               std::abs(request_.primaryWindow.bounds.top - request.primaryWindow.bounds.top) >= 6 ||
                               std::abs(request_.primaryWindow.bounds.left - request.primaryWindow.bounds.left) >= 20);
        const bool wokeFromOff = (!request_.liveEnabled && request.liveEnabled) ||
                                 (request_.isSleeping && !request.isSleeping);

        request_ = request;
        if (forceImmediateWindow || targetChanged || dipMoved || winSamplingChanged || wokeFromOff) {
            forceImmediateWindow_ = true;
            if (dipMoved || targetChanged || winSamplingChanged) {
                agileWindowCommit_ = true;
            }
        }
        if (request.secondaryWindow.id != 0 &&
            (forceImmediateWindow || secondaryChanged || winSamplingChanged || wokeFromOff)) {
            forceImmediateSecondary_ = true;
            if (secondaryChanged || winSamplingChanged) {
                agileSecondaryCommit_ = true;
            }
        }
        if (forceImmediateWallpaper || aboveChanged || wokeFromOff) {
            forceImmediateWallpaper_ = true;
            if (aboveChanged) {
                staticWallpaperDirty_ = true;
            }
        }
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
        forceImmediateWallpaper_ = true;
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
        forceImmediateWallpaper_ = true;
        forceImmediateWindow_ = true;
        forceImmediateSecondary_ = true;
        topologyResetRequested_ = true;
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

    bool hasWallpaper = false;
    WallpaperPalette currentWallpaper{};
    WindowSlotRuntime primarySlot{};
    WindowSlotRuntime secondarySlot{};

    bool lastDynamicWallpaperMode = false;
    bool initializedWallpaperMode = false;
    HWND cachedDynamicWallpaperRoot = nullptr;
    std::wstring cachedStaticWallpaperPath;
    DESKTOP_WALLPAPER_POSITION cachedStaticPos = DWPOS_FILL;
    bool cachedAboveSetting = true;

    auto nextWallpaperSampleAt = Clock::now();
    auto nextModeDetectAt = Clock::now();

    std::vector<SamplePixel> pixelScratch;
    pixelScratch.reserve(1280);
    std::vector<WindowStripRow> rowScratch;
    rowScratch.reserve(68);

    while (!stopToken.stop_requested()) {
        ColorSamplerRequest req{};
        bool immediateWin = false;
        bool agileWinCommit = false;
        bool immediateSec = false;
        bool agileSecCommit = false;
        bool immediateWp = false;
        bool staticDirty = false;
        bool topologyReset = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            req = request_;
            immediateWin = forceImmediateWindow_;
            agileWinCommit = agileWindowCommit_;
            immediateSec = forceImmediateSecondary_;
            agileSecCommit = agileSecondaryCommit_;
            immediateWp = forceImmediateWallpaper_;
            staticDirty = staticWallpaperDirty_;
            topologyReset = topologyResetRequested_;
            forceImmediateWindow_ = false;
            agileWindowCommit_ = false;
            forceImmediateSecondary_ = false;
            agileSecondaryCommit_ = false;
            forceImmediateWallpaper_ = false;
            staticWallpaperDirty_ = false;
            topologyResetRequested_ = false;
        }

        // Completely sleep (0% CPU/GPU, 0 open WGC sessions) when preset mode or display avoidance / user pause is active.
        if (!req.liveEnabled || req.isSleeping) {
            wgc.CloseAll(req.liveEnabled ? "sleep" : "preset-mode");
            printWinCapturer.ReleaseBuffers();
            ::WaitForSingleObject(wakeEvent_.Get(), INFINITE);
            continue;
        }

        if (topologyReset) {
            LogInfo("ColorSampler", "Display topology / wake reset requested — resetting WGC streams & print buffers.");
            wgc.CloseAll("topology-reset");
            printWinCapturer.ReleaseBuffers();
            wgcReady = wgc.RecoverIfDeviceLost();
            nextModeDetectAt = Clock::now();
            nextWallpaperSampleAt = Clock::now();
        }

        const auto now = Clock::now();
        bool wallpaperChanged = false;
        bool windowChanged = false;
        bool secondaryWindowChanged = false;

        // 1. Periodically detect dynamic wallpaper (Wallpaper Engine / Lively) vs static Windows wallpaper
        if (!initializedWallpaperMode || immediateWp || now >= nextModeDetectAt) {
            cachedDynamicWallpaperRoot = FindDynamicWallpaperCaptureRoot();
            const bool isDynamic = (cachedDynamicWallpaperRoot != nullptr);
            if (!initializedWallpaperMode || isDynamic != lastDynamicWallpaperMode) {
                LogInfo(
                    "ColorSampler",
                    isDynamic
                        ? ("Wallpaper source mode: DYNAMIC via persistent WGC root " + FormatHwnd(cachedDynamicWallpaperRoot))
                        : "Wallpaper source mode: STATIC via IDesktopWallpaper + WIC cache"
                );
                if (!isDynamic) {
                    wgc.CloseSlot(WgcStreamSlot::Wallpaper, "switched-to-static");
                }
                lastDynamicWallpaperMode = isDynamic;
                initializedWallpaperMode = true;
                immediateWp = true;
            }
            nextModeDetectAt = now + kWallpaperModeRedetectInterval;
        }

        // 2. Wallpaper sampling (persistent WGC @ 1Hz, or static WIC cached on-demand)
        if (cachedDynamicWallpaperRoot != nullptr && wgcReady) {
            if (immediateWp || now >= nextWallpaperSampleAt) {
                std::string err;
                const auto status = wgc.CaptureRegion(
                    WgcStreamSlot::Wallpaper,
                    "wallpaper",
                    cachedDynamicWallpaperRoot,
                    [&req](UINT fw, UINT fh) {
                        return BuildWallpaperRoi(fw, fh, req.taskbarGeom, req.sampleAboveTaskbar);
                    },
                    pixelScratch,
                    err
                );
                if (status == CaptureStatus::Ok) {
                    const WallpaperPalette extracted = ExtractWallpaperPalette(pixelScratch);
                    const float wpDelta = hasWallpaper ? WallpaperPaletteMaxDelta(extracted, currentWallpaper) : 1.0f;
                    if (!hasWallpaper || wpDelta >= 0.008f) {
                        const bool significantLog = !hasWallpaper || wpDelta >= 0.045f;
                        currentWallpaper = extracted;
                        hasWallpaper = true;
                        wallpaperChanged = true;
                        if (significantLog) {
                            LogDebug(
                                "ColorSampler",
                                "Dynamic wallpaper palette updated: deep=" + FormatRgb(extracted.deep) +
                                    " blue=" + FormatRgb(extracted.blue) +
                                    " sky=" + FormatRgb(extracted.skyMist) +
                                    " lav=" + FormatRgb(extracted.lavender) +
                                    " peach=" + FormatRgb(extracted.peach)
                            );
                        }
                    }
                } else if (status == CaptureStatus::Unchanged) {
                    // Dynamic wallpaper did not present a new frame since last poll; keep existing palette quietly.
                } else {
                    LogWarn("ColorSampler", "Dynamic wallpaper WGC sample failed: " + err);
                    wgcReady = wgc.RecoverIfDeviceLost();
                    // Force re-detect next cycle in case Wallpaper Engine restarted or closed
                    nextModeDetectAt = now;
                }
                nextWallpaperSampleAt = Clock::now() + kDynamicWallpaperInterval;
            }
        } else {
            wgc.CloseSlot(WgcStreamSlot::Wallpaper, "static-or-unavailable");
            // Static wallpaper path: zero ongoing GPU cost, re-read only when path/setting changes
            if (!hasWallpaper || staticDirty || immediateWp || cachedAboveSetting != req.sampleAboveTaskbar) {
                const StaticWallpaperInfo wpInfo = QueryStaticWallpaperInfo();
                const bool needDecode =
                    !hasWallpaper ||
                    staticDirty ||
                    wpInfo.path != cachedStaticWallpaperPath ||
                    wpInfo.position != cachedStaticPos ||
                    req.sampleAboveTaskbar != cachedAboveSetting;

                if (needDecode) {
                    std::string err;
                    if (SampleStaticWallpaperWithWic(
                            wicFactory.Get(),
                            wpInfo,
                            req.taskbarGeom,
                            req.sampleAboveTaskbar,
                            pixelScratch,
                            err)) {
                        const WallpaperPalette extracted = ExtractWallpaperPalette(pixelScratch);
                        cachedStaticWallpaperPath = wpInfo.path;
                        cachedStaticPos = wpInfo.position;
                        cachedAboveSetting = req.sampleAboveTaskbar;
                        if (!hasWallpaper || WallpaperPaletteMaxDelta(extracted, currentWallpaper) >= 0.004f) {
                            currentWallpaper = extracted;
                            hasWallpaper = true;
                            wallpaperChanged = true;
                            LogDebug(
                                "ColorSampler",
                                "Static wallpaper palette updated: deep=" + FormatRgb(extracted.deep) +
                                    " blue=" + FormatRgb(extracted.blue) +
                                    " sky=" + FormatRgb(extracted.skyMist) +
                                    " lav=" + FormatRgb(extracted.lavender) +
                                    " peach=" + FormatRgb(extracted.peach)
                            );
                        }
                    } else {
                        LogWarn("ColorSampler", "Static wallpaper WIC sample failed: " + err);
                    }
                }
                nextWallpaperSampleAt = Clock::now() + kWallpaperModeRedetectInterval;
            }
        }

        // 3. Active window sampling (primary PrintWindow zero-WGC path, automatic sticky fallback to persistent WGC)
        auto sampleWindowSlot = [&](
            const PigmentTargetWindow& target,
            WindowSlotRuntime& slot,
            WgcStreamSlot wgcSlot,
            bool immediate,
            bool agile,
            const char* slotTag,
            bool& outChanged
        ) {
            slot.debouncer.SetLevel(req.colorDebounceLevel);
            const DebounceProfile debounceProfile = slot.debouncer.Profile();

            if (target.id == 0) {
                slot.lastFailedWindowId = 0;
                slot.pwFallbackWindowId = 0;
                slot.hasLastCandidate = false;
                slot.lastCandidateWindowId = 0;
                wgc.CloseSlot(wgcSlot, "no-target-window");
                return;
            }
            if (!immediate && now < slot.nextSampleAt) {
                return;
            }

            if (slot.pwFallbackWindowId != 0 && slot.pwFallbackWindowId != target.id) {
                slot.pwFallbackWindowId = 0;
                wgc.CloseSlot(wgcSlot, "target-changed-back-to-printwindow");
            }

            const HWND targetHwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(target.id));
            std::string err;
            CaptureStatus status = CaptureStatus::Failed;
            WindowPalette candidate{};
            std::string modeTag;
            std::string backendTag;

            auto captureWithPrintWindow = [&]() -> CaptureStatus {
                if (target.isDippedSmallWindow) {
                    const CaptureStatus st = printWinCapturer.CaptureRegion(
                        targetHwnd,
                        [&req, &target](UINT fw, UINT fh) {
                            return BuildWindowRoi(fw, fh, target, req.taskbarGeom);
                        },
                        pixelScratch,
                        err
                    );
                    if (st == CaptureStatus::Ok) {
                        candidate = ExtractWindowPalette(pixelScratch, currentWallpaper);
                        modeTag = " [dipped-slice]";
                        backendTag = "PW";
                    }
                    return st;
                }

                const int maxBorderScanPx = std::clamp(
                    static_cast<int>(std::lround(10.0f * std::max(1.0f, req.taskbarGeom.dpiScale))),
                    10,
                    20
                );
                const int denseRows = req.windowBorderStartPx + maxBorderScanPx + 2;
                const CaptureStatus st = printWinCapturer.CaptureWindowRows(
                    targetHwnd,
                    [&req](UINT fw, UINT fh) {
                        return BuildWindowAdaptiveStripRoi(fw, fh, req.taskbarGeom);
                    },
                    denseRows,
                    rowScratch,
                    err
                );
                if (st == CaptureStatus::Ok) {
                    const auto adaptive = ExtractWindowPaletteAdaptive(
                        rowScratch,
                        currentWallpaper,
                        req.windowSampleMode,
                        req.windowBorderStartPx,
                        maxBorderScanPx
                    );
                    candidate = adaptive.palette;
                    const char* modeName = (req.windowSampleMode == WindowSampleMode::EdgeOnly) ? "edge" : "hybrid";
                    if (adaptive.detectedDistinctBorder) {
                        modeTag = " [adaptive:" + std::string(modeName) +
                                  " start=" + std::to_string(req.windowBorderStartPx) +
                                  "px border=" + std::to_string(adaptive.detectedBorderHeightPx) + "px]";
                    } else {
                        modeTag = " [adaptive:" + std::string(modeName) +
                                  " start=" + std::to_string(req.windowBorderStartPx) + "px uniform]";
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
                        wgcSlot,
                        slotTag,
                        targetHwnd,
                        [&req, &target](UINT fw, UINT fh) {
                            return BuildWindowRoi(fw, fh, target, req.taskbarGeom);
                        },
                        pixelScratch,
                        err
                    );
                    if (st == CaptureStatus::Ok) {
                        candidate = ExtractWindowPalette(pixelScratch, currentWallpaper);
                        modeTag = " [dipped-slice]";
                        backendTag = "WGC-Persistent";
                    }
                    return st;
                }

                const int maxBorderScanPx = std::clamp(
                    static_cast<int>(std::lround(10.0f * std::max(1.0f, req.taskbarGeom.dpiScale))),
                    10,
                    20
                );
                const int denseRows = req.windowBorderStartPx + maxBorderScanPx + 2;
                const CaptureStatus st = wgc.CaptureWindowRows(
                    wgcSlot,
                    slotTag,
                    targetHwnd,
                    [&req](UINT fw, UINT fh) {
                        return BuildWindowAdaptiveStripRoi(fw, fh, req.taskbarGeom);
                    },
                    denseRows,
                    rowScratch,
                    err
                );
                if (st == CaptureStatus::Ok) {
                    const auto adaptive = ExtractWindowPaletteAdaptive(
                        rowScratch,
                        currentWallpaper,
                        req.windowSampleMode,
                        req.windowBorderStartPx,
                        maxBorderScanPx
                    );
                    candidate = adaptive.palette;
                    const char* modeName = (req.windowSampleMode == WindowSampleMode::EdgeOnly) ? "edge" : "hybrid";
                    if (adaptive.detectedDistinctBorder) {
                        modeTag = " [adaptive:" + std::string(modeName) +
                                  " start=" + std::to_string(req.windowBorderStartPx) +
                                  "px border=" + std::to_string(adaptive.detectedBorderHeightPx) + "px]";
                    } else {
                        modeTag = " [adaptive:" + std::string(modeName) +
                                  " start=" + std::to_string(req.windowBorderStartPx) + "px uniform]";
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
                            std::string("Window [") + slotTag + "] " + FormatHwnd(targetHwnd) +
                                " switched to persistent WGC fallback (PrintWindow: " + pwErr + ")."
                        );
                    }
                }
            }

            if (status == CaptureStatus::Unchanged) {
                // Static WGC fallback window did not repaint; if debouncer has a pending confirmation,
                // re-observe last raw candidate so pending confirmations still finish on schedule.
                if (slot.debouncer.HasPending() && slot.hasLastCandidate && slot.lastCandidateWindowId == target.id) {
                    const DebounceOutcome outcome = slot.debouncer.Observe(target.id, slot.lastCandidate, agile);
                    if (outcome.shouldCommit) {
                        slot.current = outcome.committedPalette;
                        slot.hasPalette = true;
                        outChanged = true;
                        LogDebug(
                            "ColorSampler",
                            std::string("Committed live window palette [") + slotTag + "|WGC-Persistent] for " +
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
                        std::string("Window [") + slotTag + "] " + FormatHwnd(targetHwnd) +
                            " unreadable (" + err + "); degrading gracefully to wallpaper-harmonized neutral palette."
                    );
                }
                candidate = MakeWallpaperFallbackWindowPalette(currentWallpaper);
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
                    std::string("Committed live window palette [") + slotTag + "|" + backendTag + "] for " +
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

        sampleWindowSlot(req.primaryWindow, primarySlot, WgcStreamSlot::PrimaryWindow, immediateWin, agileWinCommit, "primary", windowChanged);
        sampleWindowSlot(req.secondaryWindow, secondarySlot, WgcStreamSlot::SecondaryWindow, immediateSec, agileSecCommit, "secondary", secondaryWindowChanged);

        if ((wallpaperChanged || windowChanged || secondaryWindowChanged) && onUpdate_) {
            LiveColorUpdate update{};
            update.hasWallpaperPalette = hasWallpaper;
            update.wallpaperPalette = currentWallpaper;
            update.hasWindowPalette = primarySlot.hasPalette;
            update.windowPalette = primarySlot.current;
            update.hasSecondaryWindowPalette = secondarySlot.hasPalette;
            update.secondaryWindowPalette = secondarySlot.current;
            update.wallpaperChanged = wallpaperChanged;
            update.windowChanged = windowChanged;
            update.secondaryWindowChanged = secondaryWindowChanged;
            onUpdate_(update);
        }

        // Compute sleep duration until next scheduled sample without busy waiting
        const auto afterNow = Clock::now();
        auto nextDue = nextModeDetectAt;
        if (cachedDynamicWallpaperRoot != nullptr) {
            nextDue = std::min(nextDue, nextWallpaperSampleAt);
        }
        if (req.primaryWindow.id != 0) {
            nextDue = std::min(nextDue, primarySlot.nextSampleAt);
        }
        if (req.secondaryWindow.id != 0) {
            nextDue = std::min(nextDue, secondarySlot.nextSampleAt);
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
