#include "sensors/wallpaper_probe.hpp"

#include "core/logger.hpp"
#include "core/raii.hpp"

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
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace tintide::sensors {

namespace {

using Microsoft::WRL::ComPtr;

std::string FormatHwnd(HWND hwnd) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << reinterpret_cast<std::uintptr_t>(hwnd);
    return oss.str();
}

std::string FormatRect(const RECT& r) {
    std::ostringstream oss;
    oss << "[" << r.left << "," << r.top << "," << r.right << "," << r.bottom
        << " (" << (r.right - r.left) << "x" << (r.bottom - r.top) << ")]";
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
    wchar_t buf[256]{};
    const int len = ::GetClassNameW(hwnd, buf, static_cast<int>(std::size(buf)));
    if (len <= 0) {
        return {};
    }
    return Logger::WideToUtf8(std::wstring_view(buf, static_cast<std::size_t>(len)));
}

std::string GetWindowTitleUtf8(HWND hwnd) {
    wchar_t buf[256]{};
    const int len = ::GetWindowTextW(hwnd, buf, static_cast<int>(std::size(buf)));
    if (len <= 0) {
        return {};
    }
    return Logger::WideToUtf8(std::wstring_view(buf, static_cast<std::size_t>(len)));
}

std::string GetProcessBaseNameUtf8(DWORD pid) {
    if (pid == 0) {
        return "<pid=0>";
    }
    UniqueHandle proc(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) {
        return "<open-failed:" + std::to_string(::GetLastError()) + ">";
    }
    wchar_t pathBuf[1024]{};
    DWORD size = static_cast<DWORD>(std::size(pathBuf));
    if (!::QueryFullProcessImageNameW(proc.Get(), 0, pathBuf, &size) || size == 0) {
        return "<query-failed:" + std::to_string(::GetLastError()) + ">";
    }
    const std::filesystem::path fullPath(std::wstring_view(pathBuf, size));
    return Logger::WideToUtf8(fullPath.filename().wstring());
}

bool IsWallpaperProcessName(std::string_view procLower) {
    return procLower.find("wallpaper") != std::string_view::npos ||
           procLower.find("lively") != std::string_view::npos ||
           procLower.find("wec") != std::string_view::npos;
}

struct WindowNodeInfo {
    HWND hwnd = nullptr;
    HWND parent = nullptr;
    int depth = 0;
    int zIndex = -1;
    DWORD pid = 0;
    std::string className;
    std::string title;
    std::string processName;
    RECT rect{};
    bool visible = false;
    DWORD cloaked = 0;
    LONG_PTR style = 0;
    LONG_PTR exStyle = 0;
};

WindowNodeInfo InspectWindow(HWND hwnd, int depth, int zIndex) {
    WindowNodeInfo info{};
    info.hwnd = hwnd;
    info.parent = ::GetParent(hwnd);
    info.depth = depth;
    info.zIndex = zIndex;
    ::GetWindowThreadProcessId(hwnd, &info.pid);
    info.className = GetWindowClassNameUtf8(hwnd);
    info.title = GetWindowTitleUtf8(hwnd);
    info.processName = GetProcessBaseNameUtf8(info.pid);
    ::GetWindowRect(hwnd, &info.rect);
    info.visible = (::IsWindowVisible(hwnd) != FALSE);
    DWORD cloaked = 0;
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        info.cloaked = cloaked;
    }
    info.style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    info.exStyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    return info;
}

std::string FormatWindowInfo(const WindowNodeInfo& info) {
    std::ostringstream oss;
    oss << std::string(static_cast<std::size_t>(info.depth) * 2u, ' ');
    if (info.zIndex >= 0) {
        oss << "[Z=" << info.zIndex << "] ";
    }
    oss << "hwnd=" << FormatHwnd(info.hwnd)
        << " class='" << info.className << "'"
        << " proc='" << info.processName << "'(pid=" << info.pid << ")"
        << " vis=" << (info.visible ? 1 : 0)
        << " cloak=" << info.cloaked
        << " rect=" << FormatRect(info.rect);
    if (!info.title.empty()) {
        oss << " title='" << info.title << "'";
    }
    return oss.str();
}

void EnumerateChildrenRecursive(HWND parent, int depth, std::vector<WindowNodeInfo>& outList) {
    if (depth > 6) {
        return;
    }
    struct ChildCtx {
        HWND expectedParent = nullptr;
        int depth = 0;
        std::vector<HWND> directChildren;
    };
    ChildCtx ctx{};
    ctx.expectedParent = parent;
    ctx.depth = depth;

    ::EnumChildWindows(
        parent,
        [](HWND child, LPARAM lParam) -> BOOL {
            auto* c = reinterpret_cast<ChildCtx*>(lParam);
            if (::GetAncestor(child, GA_PARENT) == c->expectedParent) {
                c->directChildren.push_back(child);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx)
    );

    for (HWND child : ctx.directChildren) {
        outList.push_back(InspectWindow(child, depth, -1));
        EnumerateChildrenRecursive(child, depth + 1, outList);
    }
}

void LogAndPrint(const std::string& msg) {
    LogInfo("WallpaperProbe", msg);
    std::cout << msg << "\n";
}

void ProbeStaticWallpaper(WallpaperProbeSummary& summary) {
    LogAndPrint("--- [1] Static Wallpaper & IDesktopWallpaper Probe ---");

    wchar_t spiPath[MAX_PATH * 2]{};
    if (::SystemParametersInfoW(SPI_GETDESKWALLPAPER, static_cast<UINT>(std::size(spiPath)), spiPath, 0)) {
        const std::string utf8 = Logger::WideToUtf8(spiPath);
        LogAndPrint("SPI_GETDESKWALLPAPER: '" + utf8 + "'");
        summary.staticWallpaperPath = utf8;
    } else {
        LogWarn("WallpaperProbe", "SPI_GETDESKWALLPAPER failed: " + Logger::FormatWin32Error(::GetLastError()));
    }

    ComPtr<IDesktopWallpaper> desktopWallpaper;
    HRESULT hr = ::CoCreateInstance(
        CLSID_DesktopWallpaper,
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(&desktopWallpaper)
    );
    if (FAILED(hr)) {
        LogWarn("WallpaperProbe", "CoCreateInstance(CLSID_DesktopWallpaper) failed: " + Logger::FormatHResult(hr));
    } else {
        UINT monitorCount = 0;
        hr = desktopWallpaper->GetMonitorDevicePathCount(&monitorCount);
        if (SUCCEEDED(hr)) {
            LogAndPrint("IDesktopWallpaper monitor count: " + std::to_string(monitorCount));
            for (UINT i = 0; i < monitorCount; ++i) {
                LPWSTR monitorIdRaw = nullptr;
                hr = desktopWallpaper->GetMonitorDevicePathAt(i, &monitorIdRaw);
                if (SUCCEEDED(hr) && monitorIdRaw != nullptr) {
                    const std::wstring monitorId(monitorIdRaw);
                    ::CoTaskMemFree(monitorIdRaw);

                    RECT monRect{};
                    const HRESULT rectHr = desktopWallpaper->GetMonitorRECT(monitorId.c_str(), &monRect);

                    LPWSTR wpRaw = nullptr;
                    const HRESULT wpHr = desktopWallpaper->GetWallpaper(monitorId.c_str(), &wpRaw);
                    std::string wpUtf8;
                    if (SUCCEEDED(wpHr) && wpRaw != nullptr) {
                        wpUtf8 = Logger::WideToUtf8(wpRaw);
                        ::CoTaskMemFree(wpRaw);
                        if (i == 0 && !wpUtf8.empty()) {
                            summary.staticWallpaperPath = wpUtf8;
                        }
                    }

                    std::ostringstream oss;
                    oss << "  Monitor[" << i << "] rect="
                        << (SUCCEEDED(rectHr) ? FormatRect(monRect) : Logger::FormatHResult(rectHr))
                        << " wallpaper='" << wpUtf8 << "'";
                    LogAndPrint(oss.str());
                }
            }
        }

        DESKTOP_WALLPAPER_POSITION pos = DWPOS_CENTER;
        if (SUCCEEDED(desktopWallpaper->GetPosition(&pos))) {
            LogAndPrint("IDesktopWallpaper position enum: " + std::to_string(static_cast<int>(pos)));
        }

        COLORREF bgColor = 0;
        if (SUCCEEDED(desktopWallpaper->GetBackgroundColor(&bgColor))) {
            std::ostringstream oss;
            oss << "IDesktopWallpaper background RGB=("
                << static_cast<int>(GetRValue(bgColor)) << ","
                << static_cast<int>(GetGValue(bgColor)) << ","
                << static_cast<int>(GetBValue(bgColor)) << ")";
            LogAndPrint(oss.str());
        }
    }

    // Verify WIC can decode the static wallpaper file cleanly (zero-GPU fallback path)
    if (!summary.staticWallpaperPath.empty()) {
        const std::wstring wpath = Logger::Utf8ToWide(summary.staticWallpaperPath);
        std::error_code ec;
        const bool exists = std::filesystem::exists(wpath, ec);
        if (!exists) {
            LogAndPrint("Static wallpaper file does not exist on disk: '" + summary.staticWallpaperPath + "'");
            return;
        }

        ComPtr<IWICImagingFactory> wicFactory;
        hr = ::CoCreateInstance(
            CLSID_WICImagingFactory,
            nullptr,
            CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&wicFactory)
        );
        if (FAILED(hr)) {
            LogWarn("WallpaperProbe", "CoCreateInstance(CLSID_WICImagingFactory) failed: " + Logger::FormatHResult(hr));
            return;
        }

        ComPtr<IWICBitmapDecoder> decoder;
        hr = wicFactory->CreateDecoderFromFilename(
            wpath.c_str(),
            nullptr,
            GENERIC_READ,
            WICDecodeMetadataCacheOnDemand,
            &decoder
        );
        if (FAILED(hr)) {
            LogWarn("WallpaperProbe", "WIC CreateDecoderFromFilename failed: " + Logger::FormatHResult(hr));
            return;
        }

        ComPtr<IWICBitmapFrameDecode> frame;
        hr = decoder->GetFrame(0, &frame);
        if (SUCCEEDED(hr) && frame) {
            UINT w = 0;
            UINT h = 0;
            if (SUCCEEDED(frame->GetSize(&w, &h))) {
                summary.staticWallpaperReadable = (w > 0 && h > 0);
                LogAndPrint("WIC static wallpaper decode OK: " + std::to_string(w) + "x" + std::to_string(h));
            }
        }
    }
}

struct DiscoveredTargets {
    HWND wallpaperCaptureHwnd = nullptr;
    std::string wallpaperCaptureDesc;
    HWND wallpaperWorkerWHwnd = nullptr;
    std::string wallpaperWorkerWDesc;
    HWND progmanHwnd = nullptr;
    HWND sampleAppHwnd = nullptr;
    std::string sampleAppDesc;
};

DiscoveredTargets ProbeDesktopHierarchy(WallpaperProbeSummary& summary) {
    LogAndPrint("--- [2] Build 26300 Progman / WorkerW / Dynamic Wallpaper Tree ---");

    DiscoveredTargets targets{};
    targets.progmanHwnd = ::FindWindowW(L"Progman", nullptr);
    LogAndPrint("FindWindowW(Progman): " + FormatHwnd(targets.progmanHwnd));

    struct EnumTopCtx {
        int zCounter = 0;
        std::vector<WindowNodeInfo> interestingTop;
        HWND sampleAppHwnd = nullptr;
        std::string sampleAppDesc;
    };
    EnumTopCtx topCtx{};

    ::EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL {
            auto* ctx = reinterpret_cast<EnumTopCtx*>(lParam);
            const int z = ctx->zCounter++;
            const std::string cls = GetWindowClassNameUtf8(hwnd);
            DWORD pid = 0;
            ::GetWindowThreadProcessId(hwnd, &pid);
            const std::string proc = GetProcessBaseNameUtf8(pid);
            const std::string procLower = ToLowerAscii(proc);

            const bool isShellWall = (cls == "Progman" || cls == "WorkerW");
            const bool isWallProc = IsWallpaperProcessName(procLower);
            if (isShellWall || isWallProc) {
                ctx->interestingTop.push_back(InspectWindow(hwnd, 0, z));
            }

            // Pick one visible, non-cloaked, non-shell normal application window for WGC test
            if (ctx->sampleAppHwnd == nullptr &&
                !isShellWall &&
                !isWallProc &&
                cls != "Shell_TrayWnd" &&
                cls != "Shell_SecondaryTrayWnd" &&
                cls != "TintideHostMessageWindow" &&
                ::IsWindowVisible(hwnd) &&
                !::IsIconic(hwnd)) {
                DWORD cloaked = 0;
                const bool okCloak = SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)));
                RECT rect{};
                ::GetWindowRect(hwnd, &rect);
                const LONG width = rect.right - rect.left;
                const LONG height = rect.bottom - rect.top;
                const LONG_PTR exStyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
                const bool isTool = (exStyle & WS_EX_TOOLWINDOW) != 0;
                const bool isTransparentOverlay = ((exStyle & WS_EX_TRANSPARENT) != 0) && ((exStyle & WS_EX_LAYERED) != 0);
                if ((!okCloak || cloaked == 0) && !isTool && !isTransparentOverlay && width >= 200 && height >= 150) {
                    const std::string title = GetWindowTitleUtf8(hwnd);
                    if (!title.empty()) {
                        ctx->sampleAppHwnd = hwnd;
                        ctx->sampleAppDesc = FormatHwnd(hwnd) + " class='" + cls + "' proc='" + proc + "' title='" + title + "'";
                    }
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&topCtx)
    );

    targets.sampleAppHwnd = topCtx.sampleAppHwnd;
    targets.sampleAppDesc = topCtx.sampleAppDesc;
    summary.appWindowDesc = targets.sampleAppDesc;

    LogAndPrint("Found " + std::to_string(topCtx.interestingTop.size()) + " top-level Progman/WorkerW/Wallpaper windows:");
    for (const auto& node : topCtx.interestingTop) {
        LogAndPrint("  " + FormatWindowInfo(node));
        std::vector<WindowNodeInfo> children;
        EnumerateChildrenRecursive(node.hwnd, 1, children);
        for (const auto& child : children) {
            LogAndPrint("  " + FormatWindowInfo(child));

            const std::string childProcLower = ToLowerAscii(child.processName);
            const LONG cw = child.rect.right - child.rect.left;
            const LONG ch = child.rect.bottom - child.rect.top;
            if (targets.wallpaperCaptureHwnd == nullptr &&
                IsWallpaperProcessName(childProcLower) &&
                child.visible && cw >= 320 && ch >= 200) {
                targets.wallpaperCaptureHwnd = child.hwnd;
                targets.wallpaperCaptureDesc = FormatHwnd(child.hwnd) + " class='" + child.className +
                    "' proc='" + child.processName + "' rect=" + FormatRect(child.rect);
                summary.dynamicWallpaperFound = true;
                summary.dynamicWallpaperDesc = targets.wallpaperCaptureDesc;

                // Also note its parent WorkerW if applicable
                HWND anc = ::GetAncestor(child.hwnd, GA_PARENT);
                if (anc != nullptr && GetWindowClassNameUtf8(anc) == "WorkerW") {
                    targets.wallpaperWorkerWHwnd = anc;
                    targets.wallpaperWorkerWDesc = FormatHwnd(anc) + " (parent WorkerW of dynamic wallpaper)";
                }
            }
        }

        // Also check top-level dynamic wallpaper window directly (if not hosted inside WorkerW)
        const std::string topProcLower = ToLowerAscii(node.processName);
        const LONG tw = node.rect.right - node.rect.left;
        const LONG th = node.rect.bottom - node.rect.top;
        if (targets.wallpaperCaptureHwnd == nullptr &&
            IsWallpaperProcessName(topProcLower) &&
            node.visible && tw >= 320 && th >= 200) {
            targets.wallpaperCaptureHwnd = node.hwnd;
            targets.wallpaperCaptureDesc = FormatHwnd(node.hwnd) + " class='" + node.className +
                "' proc='" + node.processName + "' rect=" + FormatRect(node.rect);
            summary.dynamicWallpaperFound = true;
            summary.dynamicWallpaperDesc = targets.wallpaperCaptureDesc;
        }
    }

    if (summary.dynamicWallpaperFound) {
        LogAndPrint("Detected dynamic wallpaper candidate: " + targets.wallpaperCaptureDesc);
        if (targets.wallpaperWorkerWHwnd != nullptr) {
            LogAndPrint("Dynamic wallpaper parent WorkerW    : " + targets.wallpaperWorkerWDesc);
        }
    } else {
        LogAndPrint("No dynamic wallpaper process window found under Progman/WorkerW (static wallpaper mode).");
    }

    if (targets.sampleAppHwnd != nullptr) {
        LogAndPrint("Sample application window for WGC   : " + targets.sampleAppDesc);
    } else {
        LogAndPrint("No visible non-shell application window found for WGC test.");
    }

    return targets;
}

struct SingleWgcResult {
    bool itemCreated = false;
    bool borderDisableOk = false;
    bool frameReceived = false;
    int width = 0;
    int height = 0;
    double elapsedMs = 0.0;
    float avgR = 0.0f;
    float avgG = 0.0f;
    float avgB = 0.0f;
    bool nonZeroPixels = false;
    std::string note;
};

SingleWgcResult TryCaptureSingleFrameWgc(
    ID3D11Device* d3dDevice,
    ID3D11DeviceContext* d3dContext,
    const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& winrtDevice,
    HWND targetHwnd,
    const std::string& label,
    bool borderControlAvailable
) {
    SingleWgcResult result{};
    if (targetHwnd == nullptr) {
        result.note = "target HWND is null";
        return result;
    }

    try {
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
            result.note = "CreateForWindow failed: " + Logger::FormatHResult(hrCreate);
            LogWarn("WallpaperProbe", "[" + label + "] " + result.note);
            return result;
        }
        result.itemCreated = true;

        const auto itemSize = item.Size();
        result.width = itemSize.Width;
        result.height = itemSize.Height;
        LogAndPrint("[" + label + "] WGC item created: size=" + std::to_string(itemSize.Width) +
                    "x" + std::to_string(itemSize.Height));

        if (itemSize.Width <= 0 || itemSize.Height <= 0) {
            result.note = "item reported zero size";
            return result;
        }

        auto framePool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
            winrtDevice,
            winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
            1,
            itemSize
        );
        auto session = framePool.CreateCaptureSession(item);

        // Explicitly test borderless capture (zero yellow border)
        if (borderControlAvailable) {
            try {
                session.IsBorderRequired(false);
                result.borderDisableOk = true;
                LogAndPrint("[" + label + "] session.IsBorderRequired(false) SUCCEEDED.");
            } catch (const winrt::hresult_error& ex) {
                result.borderDisableOk = false;
                LogWarn(
                    "WallpaperProbe",
                    "[" + label + "] session.IsBorderRequired(false) threw " +
                        Logger::FormatHResult(ex.code()) + " (" + Logger::WideToUtf8(ex.message().c_str()) + ")"
                );
            }
        }

        if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                L"Windows.Graphics.Capture.GraphicsCaptureSession",
                L"IsCursorCaptureEnabled")) {
            try {
                session.IsCursorCaptureEnabled(false);
            } catch (const winrt::hresult_error& ex) {
                LogWarn(
                    "WallpaperProbe",
                    "[" + label + "] IsCursorCaptureEnabled(false) threw " + Logger::FormatHResult(ex.code())
                );
            }
        }

        UniqueHandle frameEvent(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        std::atomic<bool> gotFrame{false};
        winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame capturedFrame{nullptr};

        auto token = framePool.FrameArrived(
            [&](const winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool& sender,
                const winrt::Windows::Foundation::IInspectable&) {
                if (auto frame = sender.TryGetNextFrame()) {
                    if (!gotFrame.exchange(true)) {
                        capturedFrame = std::move(frame);
                        ::SetEvent(frameEvent.Get());
                    } else {
                        frame.Close();
                    }
                }
            }
        );

        const auto startTime = std::chrono::steady_clock::now();
        session.StartCapture();

        const DWORD waitRes = ::WaitForSingleObject(frameEvent.Get(), 1800);
        result.elapsedMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - startTime
        ).count();

        framePool.FrameArrived(token);
        session.Close();

        if (waitRes == WAIT_OBJECT_0 && capturedFrame) {
            result.frameReceived = true;
            const auto contentSize = capturedFrame.ContentSize();
            result.width = contentSize.Width;
            result.height = contentSize.Height;

            // Read back a small bottom strip (up to 64px tall) to confirm real non-black pixels
            auto surface = capturedFrame.Surface();
            auto access = surface.as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            ComPtr<ID3D11Texture2D> srcTex;
            const HRESULT hrTex = access->GetInterface(IID_PPV_ARGS(&srcTex));
            if (SUCCEEDED(hrTex) && srcTex) {
                D3D11_TEXTURE2D_DESC srcDesc{};
                srcTex->GetDesc(&srcDesc);

                const UINT stripH = std::min<UINT>(64u, srcDesc.Height);
                const UINT startY = srcDesc.Height - stripH;

                D3D11_TEXTURE2D_DESC stageDesc{};
                stageDesc.Width = srcDesc.Width;
                stageDesc.Height = stripH;
                stageDesc.MipLevels = 1;
                stageDesc.ArraySize = 1;
                stageDesc.Format = srcDesc.Format;
                stageDesc.SampleDesc.Count = 1;
                stageDesc.Usage = D3D11_USAGE_STAGING;
                stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

                ComPtr<ID3D11Texture2D> stageTex;
                const HRESULT hrStage = d3dDevice->CreateTexture2D(&stageDesc, nullptr, &stageTex);
                if (SUCCEEDED(hrStage) && stageTex) {
                    D3D11_BOX box{};
                    box.left = 0;
                    box.top = startY;
                    box.front = 0;
                    box.right = srcDesc.Width;
                    box.bottom = srcDesc.Height;
                    box.back = 1;
                    d3dContext->CopySubresourceRegion(stageTex.Get(), 0, 0, 0, 0, srcTex.Get(), 0, &box);

                    D3D11_MAPPED_SUBRESOURCE mapped{};
                    const HRESULT hrMap = d3dContext->Map(stageTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
                    if (SUCCEEDED(hrMap)) {
                        double sumR = 0.0;
                        double sumG = 0.0;
                        double sumB = 0.0;
                        std::uint64_t count = 0;
                        std::uint64_t nonZero = 0;
                        const UINT stepX = std::max<UINT>(1u, srcDesc.Width / 64u);
                        const UINT stepY = std::max<UINT>(1u, stripH / 16u);
                        const auto* basePtr = static_cast<const std::uint8_t*>(mapped.pData);
                        for (UINT y = 0; y < stripH; y += stepY) {
                            const auto* row = basePtr + static_cast<std::size_t>(y) * mapped.RowPitch;
                            for (UINT x = 0; x < srcDesc.Width; x += stepX) {
                                const std::uint8_t b = row[x * 4u + 0u];
                                const std::uint8_t g = row[x * 4u + 1u];
                                const std::uint8_t r = row[x * 4u + 2u];
                                sumR += static_cast<double>(r);
                                sumG += static_cast<double>(g);
                                sumB += static_cast<double>(b);
                                if (r > 2 || g > 2 || b > 2) {
                                    ++nonZero;
                                }
                                ++count;
                            }
                        }
                        d3dContext->Unmap(stageTex.Get(), 0);
                        if (count > 0) {
                            result.avgR = static_cast<float>(sumR / static_cast<double>(count));
                            result.avgG = static_cast<float>(sumG / static_cast<double>(count));
                            result.avgB = static_cast<float>(sumB / static_cast<double>(count));
                            result.nonZeroPixels = (nonZero > 0);
                        }
                    } else {
                        LogWarn("WallpaperProbe", "[" + label + "] Map staging texture failed: " + Logger::FormatHResult(hrMap));
                    }
                } else {
                    LogWarn("WallpaperProbe", "[" + label + "] CreateTexture2D(staging) failed: " + Logger::FormatHResult(hrStage));
                }
            }
            capturedFrame.Close();

            std::ostringstream oss;
            oss << "[" << label << "] WGC frame OK: " << result.width << "x" << result.height
                << " in " << std::fixed << std::setprecision(1) << result.elapsedMs << " ms"
                << " bottomStripAvgRGB=(" << std::setprecision(0)
                << result.avgR << "," << result.avgG << "," << result.avgB << ")"
                << " nonBlack=" << (result.nonZeroPixels ? "YES" : "NO");
            LogAndPrint(oss.str());
        } else {
            result.note = "timed out waiting for first frame (" + std::to_string(static_cast<int>(result.elapsedMs)) + " ms)";
            LogWarn("WallpaperProbe", "[" + label + "] " + result.note);
        }

        framePool.Close();
    } catch (const winrt::hresult_error& ex) {
        result.note = "WinRT exception " + Logger::FormatHResult(ex.code()) +
            " (" + Logger::WideToUtf8(ex.message().c_str()) + ")";
        LogWarn("WallpaperProbe", "[" + label + "] " + result.note);
    }

    return result;
}

void ProbeWgcOnMtaThread(const DiscoveredTargets& targets, WallpaperProbeSummary& summary) {
    LogAndPrint("--- [3] WinRT WGC Borderless Capture Sanity Probe (MTA Thread) ---");

    std::thread worker([&targets, &summary]() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error& ex) {
            LogWarn("WallpaperProbe", "winrt::init_apartment(MTA) failed: " + Logger::FormatHResult(ex.code()));
            return;
        }

        try {
            summary.wgcSupported = winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported();
            summary.borderControlAvailable = winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                L"Windows.Graphics.Capture.GraphicsCaptureSession",
                L"IsBorderRequired"
            );
            LogAndPrint(
                std::string("GraphicsCaptureSession::IsSupported = ") + (summary.wgcSupported ? "TRUE" : "FALSE") +
                ", IsBorderRequired API = " + (summary.borderControlAvailable ? "PRESENT" : "ABSENT")
            );
            if (!summary.wgcSupported) {
                return;
            }

            ComPtr<ID3D11Device> d3dDevice;
            ComPtr<ID3D11DeviceContext> d3dContext;
            const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
            const HRESULT hrDev = ::D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_HARDWARE,
                nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                levels,
                static_cast<UINT>(std::size(levels)),
                D3D11_SDK_VERSION,
                &d3dDevice,
                nullptr,
                &d3dContext
            );
            if (FAILED(hrDev) || !d3dDevice || !d3dContext) {
                LogWarn("WallpaperProbe", "D3D11CreateDevice for WGC probe failed: " + Logger::FormatHResult(hrDev));
                return;
            }

            ComPtr<IDXGIDevice> dxgiDevice;
            const HRESULT hrDxgi = d3dDevice.As(&dxgiDevice);
            if (FAILED(hrDxgi) || !dxgiDevice) {
                LogWarn("WallpaperProbe", "QI IDXGIDevice failed: " + Logger::FormatHResult(hrDxgi));
                return;
            }

            winrt::com_ptr<::IInspectable> inspectable;
            const HRESULT hrWrap = ::CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), inspectable.put());
            if (FAILED(hrWrap) || !inspectable) {
                LogWarn("WallpaperProbe", "CreateDirect3D11DeviceFromDXGIDevice failed: " + Logger::FormatHResult(hrWrap));
                return;
            }
            const auto winrtDevice = inspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();

            // Test A: Dynamic wallpaper render window (if present), plus its parent WorkerW, AND top-level Progman
            if (targets.wallpaperCaptureHwnd != nullptr) {
                const auto res = TryCaptureSingleFrameWgc(
                    d3dDevice.Get(),
                    d3dContext.Get(),
                    winrtDevice,
                    targets.wallpaperCaptureHwnd,
                    "DynamicWallpaper",
                    summary.borderControlAvailable
                );
                summary.wallpaperWgcCaptured = summary.wallpaperWgcCaptured || res.frameReceived;
                summary.borderDisableSucceeded = summary.borderDisableSucceeded || res.borderDisableOk;

                if (targets.wallpaperWorkerWHwnd != nullptr &&
                    targets.wallpaperWorkerWHwnd != targets.wallpaperCaptureHwnd) {
                    const auto workerRes = TryCaptureSingleFrameWgc(
                        d3dDevice.Get(),
                        d3dContext.Get(),
                        winrtDevice,
                        targets.wallpaperWorkerWHwnd,
                        "DynamicWallpaperParentWorkerW",
                        summary.borderControlAvailable
                    );
                    summary.wallpaperWgcCaptured = summary.wallpaperWgcCaptured || workerRes.frameReceived;
                    summary.borderDisableSucceeded = summary.borderDisableSucceeded || workerRes.borderDisableOk;
                }
            }

            if (targets.progmanHwnd != nullptr) {
                const auto progRes = TryCaptureSingleFrameWgc(
                    d3dDevice.Get(),
                    d3dContext.Get(),
                    winrtDevice,
                    targets.progmanHwnd,
                    "TopLevelProgman",
                    summary.borderControlAvailable
                );
                summary.wallpaperWgcCaptured = summary.wallpaperWgcCaptured || progRes.frameReceived;
                summary.borderDisableSucceeded = summary.borderDisableSucceeded || progRes.borderDisableOk;
            }

            // Test B: One normal visible application window
            if (targets.sampleAppHwnd != nullptr) {
                const auto appRes = TryCaptureSingleFrameWgc(
                    d3dDevice.Get(),
                    d3dContext.Get(),
                    winrtDevice,
                    targets.sampleAppHwnd,
                    "SampleAppWindow",
                    summary.borderControlAvailable
                );
                summary.appWindowWgcCaptured = appRes.frameReceived;
                summary.borderDisableSucceeded = summary.borderDisableSucceeded || appRes.borderDisableOk;
            }
        } catch (const winrt::hresult_error& ex) {
            LogWarn(
                "WallpaperProbe",
                "Unexpected WinRT exception in WGC probe: " + Logger::FormatHResult(ex.code()) +
                    " (" + Logger::WideToUtf8(ex.message().c_str()) + ")"
            );
        }

        winrt::uninit_apartment();
    });

    worker.join();
}

} // namespace

WallpaperProbeSummary RunWallpaperAndWgcProbe() {
    WallpaperProbeSummary summary{};

    LogAndPrint("================================================================");
    LogAndPrint("[Tintide Step 2A - Build 26300 Wallpaper & WGC Read-Only Probe]");

    if (HWND tray = ::FindWindowW(L"Shell_TrayWnd", nullptr)) {
        RECT trayRect{};
        ::GetWindowRect(tray, &trayRect);
        const UINT dpi = ::GetDpiForWindow(tray);
        LogAndPrint("Primary Shell_TrayWnd: " + FormatHwnd(tray) + " rect=" + FormatRect(trayRect) +
                    " dpi=" + std::to_string(dpi));
    }

    ProbeStaticWallpaper(summary);
    const DiscoveredTargets targets = ProbeDesktopHierarchy(summary);
    ProbeWgcOnMtaThread(targets, summary);

    LogAndPrint("--- [Summary] ---");
    LogAndPrint(
        std::string("StaticWallpaperReadable=") + (summary.staticWallpaperReadable ? "YES" : "NO") +
        " DynamicWallpaperFound=" + (summary.dynamicWallpaperFound ? "YES" : "NO") +
        " WgcSupported=" + (summary.wgcSupported ? "YES" : "NO") +
        " BorderDisableOk=" + (summary.borderDisableSucceeded ? "YES" : "NO") +
        " WallpaperWgcCaptured=" + (summary.wallpaperWgcCaptured ? "YES" : "NO") +
        " AppWindowWgcCaptured=" + (summary.appWindowWgcCaptured ? "YES" : "NO")
    );
    LogAndPrint("================================================================");

    return summary;
}

} // namespace tintide::sensors
