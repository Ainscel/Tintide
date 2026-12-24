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
#include <unordered_set>
#include <vector>

namespace tintide::tap {

// Supports two modes via InitializeXamlDiagnosticsEx wszInitializationData:
// - "probe"         : Read-only visual tree & compositor diagnostic dump
// - "serve:<hex64>" : One-shot zero-reentrancy multi-monitor handle scan, immediate
//                     Unadvise + site release, followed by a persistent dormant Named Pipe
//                     server (\\.\pipe\TintideTapServerV2_<explorerPid>) so Tintide.exe
//                     can mount/detach/reconnect all monitors without re-injecting.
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
        PersistentServe = 1,
        ReadOnlyRescanProbe = 2
    };

    // UI-thread-owned per-taskbar slot (ONLY mutated/released on taskbarDispatcher_ UI thread
    // after initial single-threaded resolution in ResolveCapturedTargetsAfterScan).
    struct TaskbarSlot {
        std::uint64_t taskbarHwnd = 0;
        bool isPrimary = false;
        bool unloaded = false;

        winrt::Windows::UI::Xaml::UIElement backgroundControl{nullptr};
        winrt::Windows::UI::Xaml::UIElement backgroundFill{nullptr};
        winrt::Windows::UI::Xaml::UIElement backgroundStroke{nullptr};
        winrt::Windows::UI::Xaml::UIElement systemTrayFrame{nullptr};

        bool savedFillState = false;
        winrt::Windows::UI::Xaml::Visibility originalFillVisibility = winrt::Windows::UI::Xaml::Visibility::Visible;
        double originalFillOpacity = 1.0;

        bool savedStrokeState = false;
        winrt::Windows::UI::Xaml::Visibility originalStrokeVisibility = winrt::Windows::UI::Xaml::Visibility::Visible;
        double originalStrokeOpacity = 1.0;

        winrt::Windows::UI::Composition::ICompositionSurface mountedSurface{nullptr};
        winrt::Windows::UI::Composition::CompositionSurfaceBrush mountedBrush{nullptr};
        winrt::Windows::UI::Composition::SpriteVisual mountedSprite{nullptr};
        winrt::Windows::UI::Composition::ContainerVisual rootContainer{nullptr};
        winrt::Windows::UI::Composition::ContainerVisual trayShadowContainer{nullptr};

        winrt::event_token sizeChangedToken{};
        bool hasSizeChangedToken = false;
        winrt::event_token unloadedToken{};
        bool hasUnloadedToken = false;
        winrt::event_token trayLayoutUpdatedToken{};
        bool hasTrayLayoutUpdatedToken = false;

        bool isMounted = false;
        bool desiredVisible = true;
        bool trayShadowEnabled = false;
        bool trayShadowLightTheme = false;
        std::uint64_t lastTrayShadowSignature = 0;
    };

    struct PendingMount {
        UniqueHandle surfaceHandle;
        float logicalWidth = 0.0f;
        float logicalHeight = 0.0f;
        bool visible = true;
    };

    // Read-Only Probe helpers
    void ProbeDispatcherAndApp() noexcept;
    void ProbeInspectableOnUiThread(
        InstanceHandle handle,
        const std::string& typeName,
        const std::string& elemName
    ) noexcept;
    void FinalizeProbeAndUnadvise(const char* reason) noexcept;

    // Zero-Reentrancy Multi-Monitor Scan & Persistent Dormant Server helpers
    InstanceHandle FindRootHandleLocked(InstanceHandle node) const;
    bool ResolveCapturedTargetsAfterScan(
        IXamlDiagnostics* diag,
        bool incremental,
        std::uint32_t* outAddedCount = nullptr
    ) noexcept;
    bool RescanSlotsOnUiThread(
        std::uint32_t& outSlotCount,
        std::uint32_t& outAddedCount
    ) noexcept;
    void RunRescanProbePassOnUiThread(int passIndex) noexcept;
    void StartPersistentPipeServerThread() noexcept;
    void DispatchMountOnUiThread(std::uint64_t sessionGen, std::uint64_t targetHwnd) noexcept;
    void MountSurfaceOnUiThread(std::uint64_t sessionGen, std::uint64_t targetHwnd) noexcept;
    void UnmountSlotOnUiThread(std::uint64_t targetHwnd) noexcept;
    void SyncSpriteSizeOnUiThread(
        std::uint64_t sessionGen,
        std::uint64_t targetHwnd,
        float fallbackW,
        float fallbackH
    ) noexcept;
    void SetVisualVisibleOnUiThread(bool visible, std::uint64_t targetHwnd) noexcept;
    void SetTrayShadowOnUiThread(bool enabled, bool lightTheme, std::uint64_t targetHwnd) noexcept;
    void RebuildTrayShadowsForSlotOnUiThread(TaskbarSlot& slot, bool forceRebuild) noexcept;
    void ClearTrayShadowsForSlotOnUiThread(TaskbarSlot& slot) noexcept;
    void RestoreSlotOnUiThread(TaskbarSlot& slot, bool releaseTargets) noexcept;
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
    std::atomic<std::uint32_t> rescanEventCount_{0};
    std::string detectedCompositor_ = "Unknown";
    std::vector<std::string> candidateNodes_;

    // Pure-data handle scan results (protected by mutex_, cleared immediately after scan)
    std::unordered_map<InstanceHandle, InstanceHandle> parentMap_;
    std::vector<InstanceHandle> scannedBackgroundControls_;
    std::vector<InstanceHandle> scannedBackgroundFills_;
    std::vector<InstanceHandle> scannedBackgroundStrokes_;
    std::vector<InstanceHandle> scannedSystemTrayFrames_;

    // Thread-safe shared state between pipe server and UI thread (protected by mutex_)
    winrt::Windows::UI::Core::CoreDispatcher taskbarDispatcher_{nullptr};
    std::unordered_set<std::uint64_t> readySlotKeys_;
    std::unordered_map<std::uint64_t, PendingMount> pendingMounts_;
    bool desiredGlobalVisible_ = true;
    bool desiredTrayShadow_ = false;
    bool desiredTrayShadowLightTheme_ = false;

    // UI-thread-owned per-taskbar slots (keyed by Shell_TrayWnd / Shell_SecondaryTrayWnd HWND)
    std::unordered_map<std::uint64_t, TaskbarSlot> slots_;

    Watchdog watchdog_;
};

} // namespace tintide::tap
