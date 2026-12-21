#pragma once

#include "core/raii.hpp"
#include "tap/watchdog.hpp"

#include <unknwn.h>
#include <ocidl.h>
#include <xamlOM.h>

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <winrt/base.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace tintide::tap {

// Supports two modes via InitializeXamlDiagnosticsEx wszInitializationData:
// - "probe"         : Step 0A read-only visual tree & compositor diagnostic dump
// - "serve:<hex64>" : One-shot zero-reentrancy handle scan, immediate Unadvise +
//                     site release, followed by a persistent dormant Named Pipe
//                     server (\\.\pipe\TintideTapServer_<explorerPid>) so Tintide.exe
//                     can detach & reconnect indefinitely without re-injecting.
class VisualTreeTap : public winrt::implements<VisualTreeTap, IObjectWithSite, IVisualTreeServiceCallback2> {
public:
    VisualTreeTap() = default;
    ~VisualTreeTap() override;

    // IObjectWithSite
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) noexcept override;
    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) noexcept override;

    // IVisualTreeServiceCallback
    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation relation,
        VisualElement element,
        VisualMutationType mutationType
    ) noexcept override;

    // IVisualTreeServiceCallback2
    HRESULT STDMETHODCALLTYPE OnElementStateChanged(
        InstanceHandle element,
        VisualElementState elementState,
        LPCWSTR context
    ) noexcept override;

private:
    enum class Mode : std::uint8_t {
        ReadOnlyProbe = 0,
        PersistentServe = 1
    };

    // Step 0A Read-Only Probe helpers
    void ProbeDispatcherAndApp() noexcept;
    void ProbeInspectableOnUiThread(
        InstanceHandle handle,
        const std::string& typeName,
        const std::string& elemName
    ) noexcept;
    void FinalizeProbeAndUnadvise(const char* reason) noexcept;

    // Step 0B+ Zero-Reentrancy Scan & Persistent Dormant Server helpers
    bool IsDescendantOf(InstanceHandle node, InstanceHandle ancestor) const;
    bool ResolveCapturedTargetsAfterScan(IXamlDiagnostics* diag) noexcept;
    void StartPersistentPipeServerThread() noexcept;
    void DispatchMountOnUiThread(std::uint64_t sessionGen) noexcept;
    void MountSurfaceOnUiThread(std::uint64_t sessionGen) noexcept;
    void SyncSpriteSizeOnUiThread(std::uint64_t sessionGen, float fallbackW, float fallbackH) noexcept;
    void SetVisualVisibleOnUiThread(bool visible) noexcept;
    void SetTrayShadowOnUiThread(bool enabled, bool lightTheme) noexcept;
    void RebuildTrayShadowsOnUiThread(bool forceRebuild) noexcept;
    void ClearTrayShadowsOnUiThread() noexcept;
    void RestoreSessionAsync(
        std::uint64_t sessionGen,
        const char* reason,
        std::int64_t triggerQpc,
        bool releaseTargetsAndTeardown
    ) noexcept;
    void RestoreTaskbarOnUiThread(
        const char* reason,
        std::int64_t triggerQpc,
        bool releaseTargets
    ) noexcept;

    std::mutex mutex_;
    winrt::com_ptr<IUnknown> site_;
    winrt::com_ptr<IXamlDiagnostics> xamlDiagnostics_;
    winrt::com_ptr<IVisualTreeService3> visualTreeService_;

    Mode mode_ = Mode::ReadOnlyProbe;
    std::uint64_t dllHash_ = 0;

    std::atomic<bool> advised_{false};
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> shutdownRequested_{false};

    // Session generation tracking for idempotent recovery & reconnect
    std::atomic<std::uint64_t> nextSessionGen_{0};
    std::atomic<std::uint64_t> activeSessionGen_{0};

    // Probe telemetry
    std::atomic<bool> compositorProbed_{false};
    std::atomic<std::uint32_t> addedCount_{0};
    std::atomic<std::uint32_t> removedCount_{0};
    std::atomic<std::uint32_t> candidateInspectCount_{0};
    std::string detectedCompositor_ = "Unknown";
    std::vector<std::string> candidateNodes_;

    // Pure-data handle scan results (protected by mutex_)
    std::unordered_map<InstanceHandle, InstanceHandle> parentMap_;
    InstanceHandle backgroundControlHandle_ = 0;
    InstanceHandle backgroundFillHandle_ = 0;
    InstanceHandle backgroundStrokeHandle_ = 0;
    InstanceHandle systemTrayFrameHandle_ = 0;

    // UI-thread-owned WinRT objects (ONLY mutated/released on taskbarDispatcher_ UI thread)
    winrt::Windows::UI::Core::CoreDispatcher taskbarDispatcher_{nullptr};
    winrt::Windows::UI::Xaml::UIElement backgroundControl_{nullptr};
    winrt::Windows::UI::Xaml::UIElement backgroundFill_{nullptr};
    winrt::Windows::UI::Xaml::UIElement backgroundStroke_{nullptr};
    winrt::Windows::UI::Xaml::UIElement systemTrayFrame_{nullptr};

    bool savedFillState_ = false;
    winrt::Windows::UI::Xaml::Visibility originalFillVisibility_ = winrt::Windows::UI::Xaml::Visibility::Visible;
    double originalFillOpacity_ = 1.0;

    bool savedStrokeState_ = false;
    winrt::Windows::UI::Xaml::Visibility originalStrokeVisibility_ = winrt::Windows::UI::Xaml::Visibility::Visible;
    double originalStrokeOpacity_ = 1.0;

    winrt::Windows::UI::Composition::ICompositionSurface mountedSurface_{nullptr};
    winrt::Windows::UI::Composition::CompositionSurfaceBrush mountedBrush_{nullptr};
    winrt::Windows::UI::Composition::SpriteVisual mountedSprite_{nullptr};
    winrt::Windows::UI::Composition::ContainerVisual rootContainer_{nullptr};
    winrt::Windows::UI::Composition::ContainerVisual trayShadowContainer_{nullptr};
    winrt::event_token sizeChangedToken_{};
    bool hasSizeChangedToken_ = false;
    winrt::event_token trayLayoutUpdatedToken_{};
    bool hasTrayLayoutUpdatedToken_ = false;
    bool isMounted_ = false;
    bool trayShadowEnabled_ = false;
    bool trayShadowLightTheme_ = false;
    std::uint64_t lastTrayShadowSignature_ = 0;

    // Pending surface parameters for next MountSurfaceOnUiThread (protected by mutex_)
    UniqueHandle pendingSurfaceHandle_;
    float requestedLogicalWidth_ = 0.0f;
    float requestedLogicalHeight_ = 0.0f;
    bool desiredVisible_ = true;
    bool desiredTrayShadow_ = false;
    bool desiredTrayShadowLightTheme_ = false;

    Watchdog watchdog_;
};

} // namespace tintide::tap
