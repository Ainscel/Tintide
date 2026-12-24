#include "tap/visual_tree_tap.hpp"

#include "core/tap_contract.hpp"
#include "tap/tap_logger.hpp"

#include <windows.ui.composition.interop.h>
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include <winstring.h>
#include <wrl/client.h>

#ifdef GetCurrentTime
#undef GetCurrentTime
#endif

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Composition.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Xaml.Automation.Peers.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <memory>
#include <sstream>
#include <thread>

namespace tintide::tap {

namespace {

constexpr GUID kMicrosoftCompositorInteropIid = {
    0x735081dc,
    0x5e24,
    0x45da,
    {0xa3, 0x8f, 0xe3, 0x2c, 0xc3, 0x49, 0xa9, 0xa0}
};

std::string SafeBstrToUtf8(BSTR value) {
    if (value == nullptr) {
        return {};
    }
    const UINT len = ::SysStringLen(value);
    if (len == 0) {
        return {};
    }
    return TapLogger::WideToUtf8(std::wstring_view(value, len));
}

std::string GetInspectableClassName(::IInspectable* inspectable) {
    if (inspectable == nullptr) {
        return "<null>";
    }
    HSTRING rawName = nullptr;
    const HRESULT hr = inspectable->GetRuntimeClassName(&rawName);
    if (FAILED(hr) || rawName == nullptr) {
        return "<GetRuntimeClassName failed: " + TapLogger::FormatHResult(hr) + ">";
    }
    winrt::hstring owned;
    winrt::attach_abi(owned, rawName);
    return TapLogger::WideToUtf8(std::wstring_view(owned));
}

std::string ToLowerAscii(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool IsInterestingTaskbarNode(std::string_view typeName, std::string_view elemName) {
    const std::string t = ToLowerAscii(typeName);
    const std::string n = ToLowerAscii(elemName);
    auto has = [](const std::string& hay, std::string_view needle) {
        return hay.find(needle) != std::string::npos;
    };
    return has(n, "background") ||
           has(n, "stroke") ||
           has(n, "fill") ||
           has(n, "rootgrid") ||
           has(n, "taskbar") ||
           has(n, "frame") ||
           has(n, "chrome") ||
           has(n, "systemtray") ||
           has(n, "clock") ||
           has(n, "notify") ||
           has(t, "taskbar") ||
           has(t, "rootgrid") ||
           has(t, "systemtray") ||
           has(t, "clock") ||
           has(t, "textblock");
}

double ElapsedMsSinceQpc(std::int64_t startQpc) {
    if (startQpc == 0) {
        return 0.0;
    }
    LARGE_INTEGER now{};
    LARGE_INTEGER freq{};
    ::QueryPerformanceCounter(&now);
    ::QueryPerformanceFrequency(&freq);
    if (freq.QuadPart <= 0) {
        return 0.0;
    }
    return static_cast<double>(now.QuadPart - startQpc) * 1000.0 / static_cast<double>(freq.QuadPart);
}

bool ReadExactBytes(HANDLE pipe, void* buffer, DWORD totalBytes) {
    auto* dst = static_cast<std::uint8_t*>(buffer);
    DWORD offset = 0;
    while (offset < totalBytes) {
        DWORD readNow = 0;
        if (!::ReadFile(pipe, dst + offset, totalBytes - offset, &readNow, nullptr)) {
            return false;
        }
        if (readNow == 0) {
            return false;
        }
        offset += readNow;
    }
    return true;
}

bool WriteExactBytes(HANDLE pipe, const void* buffer, DWORD totalBytes) {
    const auto* src = static_cast<const std::uint8_t*>(buffer);
    DWORD offset = 0;
    while (offset < totalBytes) {
        DWORD writtenNow = 0;
        if (!::WriteFile(pipe, src + offset, totalBytes - offset, &writtenNow, nullptr)) {
            return false;
        }
        if (writtenNow == 0) {
            return false;
        }
        offset += writtenNow;
    }
    return true;
}

winrt::Windows::UI::Xaml::UIElement TryResolveUiElement(IXamlDiagnostics* diag, InstanceHandle handle, const char* role) {
    if (diag == nullptr || handle == 0) {
        return nullptr;
    }
    Microsoft::WRL::ComPtr<::IInspectable> inspectable;
    const HRESULT hr = diag->GetIInspectableFromHandle(handle, inspectable.GetAddressOf());
    if (FAILED(hr) || !inspectable) {
        TapLogger::Instance().Warn(
            std::string("ResolveUiElement(") + role + ") GetIInspectableFromHandle failed -> " +
            TapLogger::FormatHResult(hr)
        );
        return nullptr;
    }
    winrt::Windows::Foundation::IInspectable wfInsp{nullptr};
    winrt::copy_from_abi(wfInsp, inspectable.Get());
    auto uiElem = wfInsp.try_as<winrt::Windows::UI::Xaml::UIElement>();
    if (!uiElem) {
        TapLogger::Instance().Warn(std::string("ResolveUiElement(") + role + ") is not a UIElement.");
    }
    return uiElem;
}

} // namespace

VisualTreeTap::~VisualTreeTap() {
    stopRequested_.store(true);
    shutdownRequested_.store(true);
    watchdog_.Stop();
    if (mode_ == Mode::ReadOnlyProbe) {
        FinalizeProbeAndUnadvise("destructor");
    }
}

HRESULT STDMETHODCALLTYPE VisualTreeTap::SetSite(IUnknown* pUnkSite) noexcept {
    try {
        auto& log = TapLogger::Instance();
        if (pUnkSite == nullptr) {
            log.Info("VisualTreeTap::SetSite(nullptr) received.");
            stopRequested_.store(true);
            if (mode_ == Mode::ReadOnlyProbe) {
                FinalizeProbeAndUnadvise("SetSite(nullptr)");
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                site_ = nullptr;
            }
            return S_OK;
        }

        log.Info("================================================================");
        log.Info("VisualTreeTap::SetSite(non-null) entered.");

        winrt::com_ptr<IXamlDiagnostics> diag;
        const HRESULT hrDiag = pUnkSite->QueryInterface(IID_PPV_ARGS(diag.put()));
        log.Info("QI IXamlDiagnostics -> " + TapLogger::FormatHResult(hrDiag));

        winrt::com_ptr<IVisualTreeService3> vts3;
        const HRESULT hrVts3 = pUnkSite->QueryInterface(IID_PPV_ARGS(vts3.put()));
        log.Info("QI IVisualTreeService3 -> " + TapLogger::FormatHResult(hrVts3));

        if (FAILED(hrVts3) || !vts3 || FAILED(hrDiag) || !diag) {
            log.Error("Required XAML Diagnostics interfaces unavailable; leaving taskbar untouched.");
            return FAILED(hrVts3) ? hrVts3 : hrDiag;
        }

        std::string initDataStr;
        {
            tintide::UniqueBstr initData;
            const HRESULT hrInit = diag->GetInitializationData(initData.Put());
            if (SUCCEEDED(hrInit)) {
                initDataStr = SafeBstrToUtf8(initData.Get());
                log.Info("IXamlDiagnostics::GetInitializationData -> \"" + initDataStr + "\"");
            } else {
                log.Warn("IXamlDiagnostics::GetInitializationData failed -> " + TapLogger::FormatHResult(hrInit));
            }
        }

        if (initDataStr.rfind("serve:", 0) == 0) {
            mode_ = Mode::PersistentServe;
            try {
                dllHash_ = std::stoull(initDataStr.substr(6), nullptr, 16);
            } catch (...) {
                dllHash_ = 0;
            }
            std::ostringstream oss;
            oss << "TAP mode = PersistentServe (dllHash=0x" << std::hex << dllHash_ << ").";
            log.Info(oss.str());
        } else if (initDataStr == "probe-rescan") {
            mode_ = Mode::ReadOnlyRescanProbe;
            log.Info("TAP mode = ReadOnlyRescanProbe (same-UI-thread repeated Advise/Unadvise verification).");
        } else {
            mode_ = Mode::ReadOnlyProbe;
            log.Info("TAP mode = ReadOnlyProbe.");
        }

        stopRequested_.store(false);
        shutdownRequested_.store(false);

        if (mode_ == Mode::ReadOnlyRescanProbe) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                xamlDiagnostics_ = diag;
                visualTreeService_ = vts3;
                taskbarDispatcher_ = nullptr;
            }

            // Pass 1 on SetSite (XAML UI) thread.
            RunRescanProbePassOnUiThread(1);

            winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                dispatcher = taskbarDispatcher_;
            }
            if (!dispatcher) {
                log.Warn("[RescanProbe] No CoreDispatcher resolved in Pass 1; cleaning up immediately.");
                xamlDiagnostics_ = nullptr;
                visualTreeService_ = nullptr;
                return S_OK;
            }

            // Schedule Pass 2 (+1000ms) and Pass 3 (+2000ms) back onto the EXACT same UI thread,
            // then release vts3/diag on UI thread after Pass 3.
            winrt::com_ptr<VisualTreeTap> selfKeepAlive;
            selfKeepAlive.copy_from(this);
            std::thread([selfKeepAlive, dispatcher]() {
                for (int pass = 2; pass <= 3; ++pass) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                    if (selfKeepAlive->stopRequested_.load()) {
                        return;
                    }
                    dispatcher.RunAsync(
                        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                        winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, pass]() {
                            selfKeepAlive->RunRescanProbePassOnUiThread(pass);
                            if (pass == 3) {
                                selfKeepAlive->visualTreeService_ = nullptr;
                                selfKeepAlive->xamlDiagnostics_ = nullptr;
                                selfKeepAlive->slots_.clear();
                                {
                                    std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                                    selfKeepAlive->taskbarDispatcher_ = nullptr;
                                    selfKeepAlive->readySlotKeys_.clear();
                                }
                                TapLogger::Instance().Info(
                                    "[RescanProbe] Pass 3 complete; released vts3/diag cleanly on UI thread."
                                );
                            }
                        })
                    );
                }
            }).detach();

            return S_OK;
        }

        if (mode_ == Mode::PersistentServe) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                parentMap_.clear();
                scannedBackgroundControls_.clear();
                scannedBackgroundFills_.clear();
                scannedBackgroundStrokes_.clear();
                scannedSystemTrayFrames_.clear();
                readySlotKeys_.clear();
                pendingMounts_.clear();
            }
            slots_.clear();

            // 1. One-shot zero-reentrancy handle scan on the SetSite thread.
            const HRESULT hrAdvise = vts3->AdviseVisualTreeChange(this);
            log.Info("IVisualTreeService3::AdviseVisualTreeChange (zero-reentrancy multi-monitor scan) -> " + TapLogger::FormatHResult(hrAdvise));
            if (FAILED(hrAdvise)) {
                return hrAdvise;
            }

            // 2. Resolve all captured taskbar subtrees & pair each to Shell_*TrayWnd via
            //    IDesktopWindowXamlSourceNative AFTER AdviseVisualTreeChange returns (outside callback).
            const bool resolvedOk = ResolveCapturedTargetsAfterScan(diag.get(), false);

            // 3. Immediately Unadvise on the EXACT SAME thread so idle overhead is zero.
            //    Retain vts3/diag ONLY for same-UI-thread on-demand incremental rescan (released on
            //    UI thread during ShutdownTap); never retain site_ to avoid COM refcount cycles.
            const HRESULT hrUnadvise = vts3->UnadviseVisualTreeChange(this);
            log.Info("IVisualTreeService3::UnadviseVisualTreeChange (same-thread immediate) -> " + TapLogger::FormatHResult(hrUnadvise));

            {
                std::lock_guard<std::mutex> lock(mutex_);
                parentMap_.clear();
                scannedBackgroundControls_.clear();
                scannedBackgroundFills_.clear();
                scannedBackgroundStrokes_.clear();
                scannedSystemTrayFrames_.clear();
            }

            if (!resolvedOk) {
                xamlDiagnostics_ = nullptr;
                visualTreeService_ = nullptr;
                log.Warn("No taskbar BackgroundControl ready during initial scan; exiting cleanly for host retry.");
                return S_OK;
            }

            xamlDiagnostics_ = diag;
            visualTreeService_ = vts3;

            // 4. Launch persistent dormant Named Pipe server inside explorer.exe so Tintide.exe can
            //    mount, incrementally rescan & reconnect all monitors without re-injecting.
            StartPersistentPipeServerThread();
            return S_OK;
        }

        // --- Step 0A Read-Only Probe mode ---
        {
            std::lock_guard<std::mutex> lock(mutex_);
            site_.copy_from(pUnkSite);
            xamlDiagnostics_ = diag;
            visualTreeService_ = vts3;
            candidateNodes_.clear();
        }

        ProbeDispatcherAndApp();

        const HRESULT hrAdvise = vts3->AdviseVisualTreeChange(this);
        log.Info("IVisualTreeService3::AdviseVisualTreeChange -> " + TapLogger::FormatHResult(hrAdvise));
        if (FAILED(hrAdvise)) {
            return hrAdvise;
        }
        advised_.store(true);

        winrt::com_ptr<VisualTreeTap> selfKeepAlive;
        selfKeepAlive.copy_from(this);
        std::thread([selfKeepAlive]() {
            for (int i = 0; i < 25; ++i) {
                if (selfKeepAlive->stopRequested_.load()) {
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            selfKeepAlive->FinalizeProbeAndUnadvise("probe-timeout-2500ms");
        }).detach();

        return S_OK;
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Error(
            "VisualTreeTap::SetSite winrt exception: " + TapLogger::FormatHResult(ex.code()) +
            " msg=" + TapLogger::WideToUtf8(ex.message())
        );
        return ex.code();
    } catch (...) {
        TapLogger::Instance().Error("VisualTreeTap::SetSite unknown exception.");
        return E_FAIL;
    }
}

HRESULT STDMETHODCALLTYPE VisualTreeTap::GetSite(REFIID riid, void** ppvSite) noexcept {
    if (ppvSite == nullptr) {
        return E_POINTER;
    }
    *ppvSite = nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!site_) {
        return E_FAIL;
    }
    return site_->QueryInterface(riid, ppvSite);
}

InstanceHandle VisualTreeTap::FindRootHandleLocked(InstanceHandle node) const {
    if (node == 0) {
        return 0;
    }
    InstanceHandle cur = node;
    for (int depth = 0; depth < 64 && cur != 0; ++depth) {
        const auto it = parentMap_.find(cur);
        if (it == parentMap_.end() || it->second == 0) {
            return cur;
        }
        cur = it->second;
    }
    return cur;
}

HRESULT STDMETHODCALLTYPE VisualTreeTap::OnVisualTreeChange(
    ParentChildRelation relation,
    VisualElement element,
    VisualMutationType mutationType
) noexcept {
    try {
        if (mode_ == Mode::PersistentServe || mode_ == Mode::ReadOnlyRescanProbe) {
            // HARD SAFETY: Pure C++ handle bookkeeping ONLY — ZERO COM/WinRT calls inside callback.
            if (mode_ == Mode::ReadOnlyRescanProbe) {
                rescanEventCount_.fetch_add(1, std::memory_order_relaxed);
            }
            if (mutationType == VisualMutationType::Remove) {
                return S_OK;
            }
            const std::string typeName = SafeBstrToUtf8(element.Type);
            const std::string elemName = SafeBstrToUtf8(element.Name);

            std::lock_guard<std::mutex> lock(mutex_);
            parentMap_[element.Handle] = relation.Parent;

            if (typeName == "Taskbar.TaskbarBackground" && elemName == "BackgroundControl") {
                scannedBackgroundControls_.push_back(element.Handle);
            } else if (elemName == "BackgroundFill") {
                scannedBackgroundFills_.push_back(element.Handle);
            } else if (elemName == "BackgroundStroke") {
                scannedBackgroundStrokes_.push_back(element.Handle);
            } else if (typeName == "SystemTray.SystemTrayFrame") {
                scannedSystemTrayFrames_.push_back(element.Handle);
            }
            return S_OK;
        }

        // --- Step 0A Read-Only Probe mode ---
        if (mutationType == VisualMutationType::Remove) {
            removedCount_.fetch_add(1);
            return S_OK;
        }

        const std::uint32_t seq = addedCount_.fetch_add(1) + 1;
        const std::string typeName = SafeBstrToUtf8(element.Type);
        const std::string elemName = SafeBstrToUtf8(element.Name);
        const bool interesting = IsInterestingTaskbarNode(typeName, elemName);

        if (seq <= 250 || interesting) {
            std::ostringstream oss;
            oss << "[VT #" << seq << "] handle=0x" << std::hex << element.Handle
                << " parent=0x" << relation.Parent
                << std::dec << " idx=" << relation.ChildIndex
                << " children=" << element.NumChildren
                << " type=\"" << typeName << "\""
                << " name=\"" << elemName << "\"";
            if (interesting) {
                oss << "  <-- CANDIDATE";
            }
            TapLogger::Instance().Info(oss.str());
        }

        if (interesting) {
            std::ostringstream summary;
            summary << "handle=0x" << std::hex << element.Handle
                    << " parent=0x" << relation.Parent
                    << " type=" << typeName
                    << " name=" << elemName;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (candidateNodes_.size() < 80) {
                    candidateNodes_.push_back(summary.str());
                }
            }
        }

        const bool isKeyMultiMonitorNode =
            (relation.Parent == 0) ||
            (typeName == "Taskbar.TaskbarFrame") ||
            (typeName == "Taskbar.TaskbarBackground" && elemName == "BackgroundControl") ||
            (elemName == "BackgroundFill") ||
            (elemName == "BackgroundStroke") ||
            (typeName == "SystemTray.SystemTrayFrame");

        const bool shouldInspect =
            (!compositorProbed_.load() && (interesting || seq <= 12)) ||
            (isKeyMultiMonitorNode && candidateInspectCount_.load() < 64) ||
            (interesting && candidateInspectCount_.load() < 12);

        if (shouldInspect) {
            candidateInspectCount_.fetch_add(1);
            ProbeInspectableOnUiThread(element.Handle, typeName, elemName);
        }

        return S_OK;
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn(
            "OnVisualTreeChange winrt exception: " + TapLogger::FormatHResult(ex.code())
        );
        return S_OK;
    } catch (...) {
        TapLogger::Instance().Warn("OnVisualTreeChange unknown exception.");
        return S_OK;
    }
}

bool VisualTreeTap::ResolveCapturedTargetsAfterScan(
    IXamlDiagnostics* diag,
    bool incremental,
    std::uint32_t* outAddedCount
) noexcept {
    if (outAddedCount != nullptr) {
        *outAddedCount = 0;
    }
    try {
        struct ScannedSubtree {
            InstanceHandle rootHandle = 0;
            InstanceHandle bgControlHandle = 0;
            InstanceHandle bgFillHandle = 0;
            InstanceHandle bgStrokeHandle = 0;
            InstanceHandle trayFrameHandle = 0;
        };

        std::unordered_map<InstanceHandle, ScannedSubtree> subtreesByRoot;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (InstanceHandle bgHandle : scannedBackgroundControls_) {
                const InstanceHandle root = FindRootHandleLocked(bgHandle);
                if (root == 0) {
                    continue;
                }
                auto& sub = subtreesByRoot[root];
                if (sub.bgControlHandle == 0) {
                    sub.rootHandle = root;
                    sub.bgControlHandle = bgHandle;
                }
            }
            for (InstanceHandle fillHandle : scannedBackgroundFills_) {
                const InstanceHandle root = FindRootHandleLocked(fillHandle);
                auto it = subtreesByRoot.find(root);
                if (it != subtreesByRoot.end() && it->second.bgFillHandle == 0) {
                    it->second.bgFillHandle = fillHandle;
                }
            }
            for (InstanceHandle strokeHandle : scannedBackgroundStrokes_) {
                const InstanceHandle root = FindRootHandleLocked(strokeHandle);
                auto it = subtreesByRoot.find(root);
                if (it != subtreesByRoot.end() && it->second.bgStrokeHandle == 0) {
                    it->second.bgStrokeHandle = strokeHandle;
                }
            }
            for (InstanceHandle trayHandle : scannedSystemTrayFrames_) {
                const InstanceHandle root = FindRootHandleLocked(trayHandle);
                auto it = subtreesByRoot.find(root);
                if (it != subtreesByRoot.end() && it->second.trayFrameHandle == 0) {
                    it->second.trayFrameHandle = trayHandle;
                }
            }
        }

        auto& log = TapLogger::Instance();
        log.Info(
            std::string(incremental ? "Incremental multi-monitor scan" : "Multi-monitor scan") +
            " discovered " + std::to_string(subtreesByRoot.size()) + " taskbar XAML subtree(s)."
        );

        if (subtreesByRoot.empty()) {
            return incremental && !slots_.empty();
        }

        winrt::Windows::UI::Core::CoreDispatcher sharedDispatcher{nullptr};
        if (incremental) {
            std::lock_guard<std::mutex> lock(mutex_);
            sharedDispatcher = taskbarDispatcher_;
        } else {
            slots_.clear();
        }

        std::unordered_set<std::uint64_t> discoveredKeys;
        std::uint32_t addedOrReplacedCount = 0;

        for (const auto& [rootHandle, sub] : subtreesByRoot) {
            Microsoft::WRL::ComPtr<::IInspectable> rootInsp;
            const HRESULT hrRoot = diag->GetIInspectableFromHandle(rootHandle, rootInsp.GetAddressOf());
            if (FAILED(hrRoot) || !rootInsp) {
                log.Warn("Failed to resolve DesktopWindowXamlSource root handle: " + TapLogger::FormatHResult(hrRoot));
                continue;
            }

            Microsoft::WRL::ComPtr<IDesktopWindowXamlSourceNative> dwxsNative;
            const HRESULT hrNative = rootInsp.As(&dwxsNative);
            if (FAILED(hrNative) || !dwxsNative) {
                log.Warn("Root handle does not implement IDesktopWindowXamlSourceNative: " + TapLogger::FormatHResult(hrNative));
                continue;
            }

            HWND islandHwnd = nullptr;
            const HRESULT hrHwnd = dwxsNative->get_WindowHandle(&islandHwnd);
            if (FAILED(hrHwnd) || islandHwnd == nullptr) {
                log.Warn("IDesktopWindowXamlSourceNative::get_WindowHandle failed: " + TapLogger::FormatHResult(hrHwnd));
                continue;
            }

            HWND parentTaskbarHwnd = ::GetParent(islandHwnd);
            if (parentTaskbarHwnd == nullptr) {
                log.Warn("DesktopWindowContentBridge has null parent HWND; skipping subtree.");
                continue;
            }

            wchar_t clsBuf[64]{};
            if (::GetClassNameW(parentTaskbarHwnd, clsBuf, 64) <= 0) {
                continue;
            }
            const std::wstring clsName(clsBuf);
            const bool isPrimary = (clsName == L"Shell_TrayWnd");
            const bool isSecondary = (clsName == L"Shell_SecondaryTrayWnd");
            if (!isPrimary && !isSecondary) {
                continue;
            }

            auto bgControl = TryResolveUiElement(diag, sub.bgControlHandle, "BackgroundControl");
            if (!bgControl) {
                continue;
            }

            const std::uint64_t taskbarKey =
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(parentTaskbarHwnd));
            discoveredKeys.insert(taskbarKey);

            // In incremental mode, never disturb existing healthy slots with the same XAML BackgroundControl.
            // However, if SystemTrayFrame was rebuilt (e.g., primary monitor swap), refresh its binding
            // and rebuild tray shadows without detaching the mounted river SpriteVisual.
            if (incremental) {
                auto existingIt = slots_.find(taskbarKey);
                if (existingIt != slots_.end() &&
                    !existingIt->second.unloaded &&
                    existingIt->second.backgroundControl == bgControl) {
                    TaskbarSlot& existingSlot = existingIt->second;
                    existingSlot.isPrimary = isPrimary;
                    if (!sharedDispatcher) {
                        sharedDispatcher = bgControl.Dispatcher();
                    }

                    auto nextTrayFrame = (sub.trayFrameHandle != 0)
                        ? TryResolveUiElement(diag, sub.trayFrameHandle, "SystemTrayFrame")
                        : winrt::Windows::UI::Xaml::UIElement{nullptr};
                    if (nextTrayFrame != existingSlot.systemTrayFrame) {
                        if (existingSlot.systemTrayFrame && existingSlot.hasTrayLayoutUpdatedToken) {
                            if (auto oldTrayFe = existingSlot.systemTrayFrame.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                                oldTrayFe.LayoutUpdated(existingSlot.trayLayoutUpdatedToken);
                            }
                            existingSlot.hasTrayLayoutUpdatedToken = false;
                        }
                        existingSlot.systemTrayFrame = std::move(nextTrayFrame);
                        existingSlot.lastTrayShadowSignature = 0;

                        if (existingSlot.systemTrayFrame) {
                            if (auto newTrayFe = existingSlot.systemTrayFrame.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                                winrt::com_ptr<VisualTreeTap> selfKeepAlive;
                                selfKeepAlive.copy_from(this);
                                existingSlot.trayLayoutUpdatedToken = newTrayFe.LayoutUpdated(
                                    [selfKeepAlive, taskbarKey](
                                        const winrt::Windows::Foundation::IInspectable&,
                                        const winrt::Windows::Foundation::IInspectable&
                                    ) {
                                        auto it = selfKeepAlive->slots_.find(taskbarKey);
                                        if (it != selfKeepAlive->slots_.end() &&
                                            !it->second.unloaded &&
                                            it->second.isMounted &&
                                            it->second.trayShadowEnabled) {
                                            selfKeepAlive->RebuildTrayShadowsForSlotOnUiThread(it->second, false);
                                        }
                                    }
                                );
                                existingSlot.hasTrayLayoutUpdatedToken = true;
                            }
                        }

                        if (existingSlot.isMounted && existingSlot.trayShadowEnabled) {
                            RebuildTrayShadowsForSlotOnUiThread(existingSlot, true);
                        } else if (!existingSlot.systemTrayFrame && existingSlot.isMounted) {
                            ClearTrayShadowsForSlotOnUiThread(existingSlot);
                        }

                        std::ostringstream trayMsg;
                        trayMsg << "Incremental rescan refreshed SystemTrayFrame binding for taskbar=0x"
                                << std::hex << taskbarKey;
                        log.Info(trayMsg.str());
                    }
                    continue;
                }
                if (existingIt != slots_.end()) {
                    std::ostringstream repMsg;
                    repMsg << "Incremental rescan replacing unloaded/rebuilt slot taskbar=0x"
                           << std::hex << taskbarKey;
                    log.Info(repMsg.str());
                    RestoreSlotOnUiThread(existingIt->second, true);
                    slots_.erase(existingIt);
                }
            }

            auto bgFill = TryResolveUiElement(diag, sub.bgFillHandle, "BackgroundFill");
            auto bgStroke = TryResolveUiElement(diag, sub.bgStrokeHandle, "BackgroundStroke");
            auto trayFrame = (sub.trayFrameHandle != 0)
                ? TryResolveUiElement(diag, sub.trayFrameHandle, "SystemTrayFrame")
                : nullptr;

            auto dispatcher = bgControl.Dispatcher();
            if (!dispatcher) {
                log.Error("BackgroundControl.Dispatcher() returned null for taskbar slot.");
                continue;
            }
            if (!sharedDispatcher) {
                sharedDispatcher = dispatcher;
            }

            TaskbarSlot slot{};
            slot.taskbarHwnd = taskbarKey;
            slot.isPrimary = isPrimary;
            slot.backgroundControl = std::move(bgControl);
            slot.backgroundFill = std::move(bgFill);
            slot.backgroundStroke = std::move(bgStroke);
            slot.systemTrayFrame = std::move(trayFrame);

            slots_[taskbarKey] = std::move(slot);
            ++addedOrReplacedCount;

            std::ostringstream pairMsg;
            pairMsg << (incremental ? "Incrementally paired XAML subtree root=0x" : "Paired XAML subtree root=0x")
                    << std::hex << rootHandle
                    << " -> bridge=0x" << reinterpret_cast<std::uintptr_t>(islandHwnd)
                    << " -> " << (isPrimary ? "Shell_TrayWnd" : "Shell_SecondaryTrayWnd")
                    << " HWND=0x" << taskbarKey
                    << " (BG=0x" << sub.bgControlHandle
                    << ", Fill=0x" << sub.bgFillHandle
                    << ", Stroke=0x" << sub.bgStrokeHandle
                    << ", Tray=0x" << sub.trayFrameHandle << ")";
            log.Info(pairMsg.str());
        }

        // Prune dead/unloaded slots that are no longer present in the live visual tree.
        std::vector<std::uint64_t> prunedKeys;
        if (incremental && !discoveredKeys.empty()) {
            for (auto it = slots_.begin(); it != slots_.end();) {
                if (!discoveredKeys.contains(it->first)) {
                    const HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(it->first));
                    const bool hwndAlive = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE);
                    if (it->second.unloaded || !hwndAlive || !it->second.isMounted) {
                        std::ostringstream pruneMsg;
                        pruneMsg << "Incremental rescan pruned stale slot taskbar=0x" << std::hex << it->first
                                 << std::dec << " (hwndAlive=" << (hwndAlive ? 1 : 0)
                                 << ", unloaded=" << (it->second.unloaded ? 1 : 0) << ")";
                        log.Info(pruneMsg.str());
                        prunedKeys.push_back(it->first);
                        RestoreSlotOnUiThread(it->second, true);
                        it = slots_.erase(it);
                        continue;
                    }
                }
                ++it;
            }
        }

        if (slots_.empty() || !sharedDispatcher) {
            log.Warn("No valid Shell_TrayWnd / Shell_SecondaryTrayWnd XAML slots paired.");
            return false;
        }

        std::unordered_set<std::uint64_t> readyKeys;
        readyKeys.reserve(slots_.size());
        for (const auto& [key, slot] : slots_) {
            if (!slot.unloaded && slot.backgroundControl) {
                readyKeys.insert(key);
            }
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            taskbarDispatcher_ = sharedDispatcher;
            readySlotKeys_ = std::move(readyKeys);
            for (std::uint64_t pk : prunedKeys) {
                pendingMounts_.erase(pk);
            }
        }

        if (outAddedCount != nullptr) {
            *outAddedCount = addedOrReplacedCount;
        }

        log.Info(
            std::string(incremental ? "Incremental rescan ready: " : "Resolved & paired ") +
            std::to_string(slots_.size()) + " taskbar XAML slot(s) (addedOrReplaced=" +
            std::to_string(addedOrReplacedCount) + ", pruned=" +
            std::to_string(prunedKeys.size()) + ")."
        );
        return true;
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Error(
            "ResolveCapturedTargetsAfterScan winrt exception: " + TapLogger::FormatHResult(ex.code())
        );
        return false;
    } catch (...) {
        TapLogger::Instance().Error("ResolveCapturedTargetsAfterScan unknown exception.");
        return false;
    }
}

bool VisualTreeTap::RescanSlotsOnUiThread(
    std::uint32_t& outSlotCount,
    std::uint32_t& outAddedCount
) noexcept {
    outSlotCount = 0;
    outAddedCount = 0;
    try {
        auto& log = TapLogger::Instance();
        if (shutdownRequested_.load() || !visualTreeService_ || !xamlDiagnostics_) {
            log.Warn("RescanSlotsOnUiThread rejected: TAP shutting down or diagnostics unavailable.");
            return false;
        }

        LARGE_INTEGER startQpc{};
        ::QueryPerformanceCounter(&startQpc);

        {
            std::lock_guard<std::mutex> lock(mutex_);
            parentMap_.clear();
            scannedBackgroundControls_.clear();
            scannedBackgroundFills_.clear();
            scannedBackgroundStrokes_.clear();
            scannedSystemTrayFrames_.clear();
        }

        const HRESULT hrAdvise = visualTreeService_->AdviseVisualTreeChange(this);
        bool resolvedOk = false;
        if (SUCCEEDED(hrAdvise)) {
            resolvedOk = ResolveCapturedTargetsAfterScan(xamlDiagnostics_.get(), true, &outAddedCount);
            const HRESULT hrUnadvise = visualTreeService_->UnadviseVisualTreeChange(this);
            if (FAILED(hrUnadvise)) {
                log.Warn("RescanSlotsOnUiThread UnadviseVisualTreeChange failed: " + TapLogger::FormatHResult(hrUnadvise));
            }
        } else {
            log.Error("RescanSlotsOnUiThread AdviseVisualTreeChange failed: " + TapLogger::FormatHResult(hrAdvise));
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            parentMap_.clear();
            scannedBackgroundControls_.clear();
            scannedBackgroundFills_.clear();
            scannedBackgroundStrokes_.clear();
            scannedSystemTrayFrames_.clear();
        }

        outSlotCount = static_cast<std::uint32_t>(slots_.size());
        const double elapsedMs = ElapsedMsSinceQpc(startQpc.QuadPart);

        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2)
            << "RescanSlotsOnUiThread completed in " << elapsedMs
            << " ms (Advise=" << TapLogger::FormatHResult(hrAdvise)
            << ", totalSlots=" << outSlotCount
            << ", addedOrReplaced=" << outAddedCount
            << ", ok=" << (resolvedOk ? "true" : "false") << ").";
        log.Info(oss.str());
        return SUCCEEDED(hrAdvise) && resolvedOk;
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Error(
            "RescanSlotsOnUiThread winrt exception: " + TapLogger::FormatHResult(ex.code())
        );
        return false;
    } catch (...) {
        TapLogger::Instance().Error("RescanSlotsOnUiThread unknown exception.");
        return false;
    }
}

void VisualTreeTap::RunRescanProbePassOnUiThread(int passIndex) noexcept {
    try {
        auto& log = TapLogger::Instance();
        LARGE_INTEGER startQpc{};
        ::QueryPerformanceCounter(&startQpc);

        if (!visualTreeService_ || !xamlDiagnostics_) {
            log.Warn("[RescanProbe] Pass " + std::to_string(passIndex) + ": vts3 or diag is null.");
            return;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            parentMap_.clear();
            scannedBackgroundControls_.clear();
            scannedBackgroundFills_.clear();
            scannedBackgroundStrokes_.clear();
            scannedSystemTrayFrames_.clear();
        }
        rescanEventCount_.store(0, std::memory_order_relaxed);

        const HRESULT hrAdvise = visualTreeService_->AdviseVisualTreeChange(this);
        const std::uint32_t events = rescanEventCount_.load(std::memory_order_relaxed);
        const bool resolvedOk = SUCCEEDED(hrAdvise) && ResolveCapturedTargetsAfterScan(xamlDiagnostics_.get(), false);
        const HRESULT hrUnadvise = SUCCEEDED(hrAdvise)
            ? visualTreeService_->UnadviseVisualTreeChange(this)
            : S_OK;

        const double elapsedMs = ElapsedMsSinceQpc(startQpc.QuadPart);
        std::size_t slotCount = slots_.size();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            parentMap_.clear();
            scannedBackgroundControls_.clear();
            scannedBackgroundFills_.clear();
            scannedBackgroundStrokes_.clear();
            scannedSystemTrayFrames_.clear();
        }
        // Release UIElement refs immediately after read-only inspection so nothing stays pinned.
        slots_.clear();

        std::ostringstream oss;
        oss << "[RescanProbe] Pass " << passIndex
            << " (TID=" << ::GetCurrentThreadId() << ")"
            << ": Advise=" << TapLogger::FormatHResult(hrAdvise)
            << ", events=" << events
            << ", resolvedOk=" << (resolvedOk ? "true" : "false")
            << ", pairedSlots=" << slotCount
            << ", Unadvise=" << TapLogger::FormatHResult(hrUnadvise)
            << ", elapsed=" << std::fixed << std::setprecision(2) << elapsedMs << " ms";
        log.Info(oss.str());
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Error(
            "[RescanProbe] Pass " + std::to_string(passIndex) + " winrt exception: " +
            TapLogger::FormatHResult(ex.code())
        );
    } catch (...) {
        TapLogger::Instance().Error(
            "[RescanProbe] Pass " + std::to_string(passIndex) + " unknown exception."
        );
    }
}

void VisualTreeTap::StartPersistentPipeServerThread() noexcept {
    winrt::com_ptr<VisualTreeTap> selfKeepAlive;
    selfKeepAlive.copy_from(this);

    std::thread([selfKeepAlive]() {
        auto& log = TapLogger::Instance();
        const DWORD explorerPid = ::GetCurrentProcessId();
        const std::wstring pipeName = std::wstring(kTapServerPipePrefix) + std::to_wstring(explorerPid);

        UniqueHandle pipe(::CreateNamedPipeW(
            pipeName.c_str(),
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1,
            8192,
            8192,
            0,
            nullptr
        ));
        if (!pipe) {
            log.Error(
                "CreateNamedPipeW(" + TapLogger::WideToUtf8(pipeName) + ") failed: " +
                TapLogger::FormatHResult(HRESULT_FROM_WIN32(::GetLastError()))
            );
            return;
        }

        log.Info("Persistent dormant TAP V2 pipe server listening on " + TapLogger::WideToUtf8(pipeName));

        while (!selfKeepAlive->shutdownRequested_.load()) {
            const BOOL connected = ::ConnectNamedPipe(pipe.Get(), nullptr);
            if (!connected) {
                const DWORD err = ::GetLastError();
                if (err != ERROR_PIPE_CONNECTED) {
                    log.Warn("ConnectNamedPipe failed: " + TapLogger::FormatHResult(HRESULT_FROM_WIN32(err)));
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    continue;
                }
            }

            log.Info("Tintide host connected to persistent TAP V2 pipe server.");
            std::uint64_t currentSessionGen = 0;

            while (!selfKeepAlive->shutdownRequested_.load()) {
                TapMessage msg{};
                if (!ReadExactBytes(pipe.Get(), &msg, static_cast<DWORD>(sizeof(msg)))) {
                    if (currentSessionGen != 0) {
                        LARGE_INTEGER qpc{};
                        ::QueryPerformanceCounter(&qpc);
                        log.Warn("Host pipe disconnected unexpectedly; triggering immediate all-taskbar recovery.");
                        selfKeepAlive->watchdog_.Stop();
                        selfKeepAlive->RestoreSessionAsync(currentSessionGen, "pipe-closed", qpc.QuadPart, false);
                        currentSessionGen = 0;
                    }
                    break;
                }

                if (msg.magic != kTapMessageMagic) {
                    log.Warn("Received TapMessage with invalid magic; ignoring.");
                    continue;
                }

                if (msg.command == TapCommand::Hello) {
                    const bool match = (msg.dllHash == selfKeepAlive->dllHash_);
                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.status = match ? TapStatus::Ok : TapStatus::HashMismatch;
                    reply.dllHash = selfKeepAlive->dllHash_;
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));

                    std::ostringstream oss;
                    oss << "Hello handshake: hostHash=0x" << std::hex << msg.dllHash
                        << " tapHash=0x" << selfKeepAlive->dllHash_
                        << " -> " << (match ? "MATCH (instant reconnect)" : "MISMATCH (upgrade required)");
                    log.Info(oss.str());
                } else if (msg.command == TapCommand::MountSurface) {
                    UniqueHandle surfHandle(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(msg.surfaceHandleValue)));
                    UniqueHandle procHandle(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(msg.hostProcessHandleValue)));
                    const std::uint64_t targetHwnd = msg.targetTaskbarHwnd;

                    bool slotReady = false;
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        slotReady = (targetHwnd != 0) && (selfKeepAlive->readySlotKeys_.count(targetHwnd) > 0);
                    }

                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.dllHash = selfKeepAlive->dllHash_;

                    if (!slotReady || !surfHandle) {
                        std::ostringstream warnMsg;
                        warnMsg << "MountSurface rejected (NotReady): targetHwnd=0x" << std::hex << targetHwnd
                                << " slotReady=" << std::dec << (slotReady ? 1 : 0)
                                << " hasSurface=" << (surfHandle ? 1 : 0);
                        log.Warn(warnMsg.str());
                        reply.status = TapStatus::NotReady;
                        WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                        continue;
                    }

                    if (currentSessionGen == 0) {
                        const std::uint64_t gen = selfKeepAlive->nextSessionGen_.fetch_add(1) + 1;
                        selfKeepAlive->activeSessionGen_.store(gen);
                        currentSessionGen = gen;
                    }
                    const std::uint64_t gen = currentSessionGen;

                    std::ostringstream oss;
                    oss << "Received MountSurface (gen=" << gen << ", taskbar=0x" << std::hex << targetHwnd
                        << "): surface=0x" << msg.surfaceHandleValue
                        << " hostProc=0x" << msg.hostProcessHandleValue
                        << std::dec << " logical=" << msg.logicalWidth << "x" << msg.logicalHeight
                        << " visible=" << msg.visible;
                    log.Info(oss.str());

                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        PendingMount pm{};
                        pm.surfaceHandle = std::move(surfHandle);
                        pm.logicalWidth = msg.logicalWidth;
                        pm.logicalHeight = msg.logicalHeight;
                        pm.visible = (msg.visible != 0);
                        selfKeepAlive->pendingMounts_[targetHwnd] = std::move(pm);
                        selfKeepAlive->desiredGlobalVisible_ = (msg.visible != 0);
                    }

                    if (procHandle) {
                        selfKeepAlive->watchdog_.Stop();
                        winrt::com_ptr<VisualTreeTap> wdKeepAlive = selfKeepAlive;
                        selfKeepAlive->watchdog_.Start(
                            std::move(procHandle),
                            [wdKeepAlive, gen](std::int64_t triggerQpc) {
                                wdKeepAlive->RestoreSessionAsync(gen, "watchdog-host-exited", triggerQpc, false);
                            }
                        );
                    }

                    selfKeepAlive->DispatchMountOnUiThread(gen, targetHwnd);

                    reply.status = TapStatus::Ok;
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                } else if (msg.command == TapCommand::RescanSlots) {
                    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        dispatcher = selfKeepAlive->taskbarDispatcher_;
                    }

                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.dllHash = selfKeepAlive->dllHash_;

                    if (!dispatcher || selfKeepAlive->shutdownRequested_.load()) {
                        log.Warn("RescanSlots rejected: dispatcher unavailable or TAP shutting down.");
                        reply.status = TapStatus::NotReady;
                        WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                        continue;
                    }

                    struct RescanSyncState {
                        UniqueHandle doneEvent;
                        std::atomic<bool> ok{false};
                        std::atomic<std::uint32_t> slotCount{0};
                        std::atomic<std::uint32_t> addedCount{0};
                    };
                    auto syncState = std::make_shared<RescanSyncState>();
                    syncState->doneEvent.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
                    if (!syncState->doneEvent) {
                        log.Error(
                            "RescanSlots CreateEventW failed: " +
                            TapLogger::FormatHResult(HRESULT_FROM_WIN32(::GetLastError()))
                        );
                        reply.status = TapStatus::Failed;
                        WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                        continue;
                    }

                    try {
                        dispatcher.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, syncState]() {
                                std::uint32_t totalSlots = 0;
                                std::uint32_t addedSlots = 0;
                                const bool ok = selfKeepAlive->RescanSlotsOnUiThread(totalSlots, addedSlots);
                                syncState->slotCount.store(totalSlots, std::memory_order_relaxed);
                                syncState->addedCount.store(addedSlots, std::memory_order_relaxed);
                                syncState->ok.store(ok, std::memory_order_release);
                                ::SetEvent(syncState->doneEvent.Get());
                            })
                        );
                    } catch (const winrt::hresult_error& ex) {
                        log.Error("RescanSlots RunAsync failed: " + TapLogger::FormatHResult(ex.code()));
                        reply.status = TapStatus::Failed;
                        WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                        continue;
                    }

                    const DWORD waitRc = ::WaitForSingleObject(syncState->doneEvent.Get(), 3000);
                    if (waitRc == WAIT_OBJECT_0 && syncState->ok.load(std::memory_order_acquire)) {
                        reply.status = TapStatus::Ok;
                    } else if (waitRc == WAIT_TIMEOUT) {
                        log.Warn("RescanSlots timed out waiting for taskbar UI thread (3000ms).");
                        reply.status = TapStatus::Failed;
                    } else {
                        reply.status = TapStatus::Failed;
                    }
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                } else if (msg.command == TapCommand::UnmountSurface) {
                    const std::uint64_t targetHwnd = msg.targetTaskbarHwnd;
                    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        selfKeepAlive->pendingMounts_.erase(targetHwnd);
                        dispatcher = selfKeepAlive->taskbarDispatcher_;
                    }
                    if (dispatcher && targetHwnd != 0) {
                        dispatcher.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, targetHwnd]() {
                                selfKeepAlive->UnmountSlotOnUiThread(targetHwnd);
                            })
                        );
                    }
                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.status = TapStatus::Ok;
                    reply.dllHash = selfKeepAlive->dllHash_;
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                } else if (msg.command == TapCommand::SyncSize) {
                    const std::uint64_t targetHwnd = msg.targetTaskbarHwnd;
                    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
                    bool hasTarget = false;
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        dispatcher = selfKeepAlive->taskbarDispatcher_;
                        hasTarget = (targetHwnd != 0) && (selfKeepAlive->readySlotKeys_.count(targetHwnd) > 0);
                    }

                    const bool sessionActive =
                        (currentSessionGen != 0) &&
                        (selfKeepAlive->activeSessionGen_.load() == currentSessionGen) &&
                        !selfKeepAlive->shutdownRequested_.load();

                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.dllHash = selfKeepAlive->dllHash_;

                    if (!sessionActive || !dispatcher || !hasTarget) {
                        reply.status = TapStatus::NotReady;
                        std::ostringstream warnMsg;
                        warnMsg << "SyncSize requested for taskbar=0x" << std::hex << targetHwnd
                                << " but TAP session/slot is not ready; reporting NotReady.";
                        log.Warn(warnMsg.str());
                    } else {
                        const std::uint64_t gen = currentSessionGen;
                        const float fallbackW = msg.logicalWidth;
                        const float fallbackH = msg.logicalHeight;
                        dispatcher.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, gen, targetHwnd, fallbackW, fallbackH]() {
                                selfKeepAlive->SyncSpriteSizeOnUiThread(gen, targetHwnd, fallbackW, fallbackH);
                            })
                        );
                        reply.status = TapStatus::Ok;
                    }
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                } else if (msg.command == TapCommand::SetVisible) {
                    const bool visible = (msg.visible != 0);
                    const std::uint64_t targetHwnd = msg.targetTaskbarHwnd;
                    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        if (targetHwnd == 0) {
                            selfKeepAlive->desiredGlobalVisible_ = visible;
                        }
                        dispatcher = selfKeepAlive->taskbarDispatcher_;
                    }
                    if (dispatcher) {
                        dispatcher.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, visible, targetHwnd]() {
                                selfKeepAlive->SetVisualVisibleOnUiThread(visible, targetHwnd);
                            })
                        );
                    }
                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.status = TapStatus::Ok;
                    reply.dllHash = selfKeepAlive->dllHash_;
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                } else if (msg.command == TapCommand::SetTrayShadow) {
                    const bool enabled = (msg.visible != 0);
                    const bool lightTheme = (msg.reserved != 0);
                    const std::uint64_t targetHwnd = msg.targetTaskbarHwnd;
                    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        if (targetHwnd == 0) {
                            selfKeepAlive->desiredTrayShadow_ = enabled;
                            selfKeepAlive->desiredTrayShadowLightTheme_ = lightTheme;
                        }
                        dispatcher = selfKeepAlive->taskbarDispatcher_;
                    }
                    if (dispatcher) {
                        dispatcher.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, enabled, lightTheme, targetHwnd]() {
                                selfKeepAlive->SetTrayShadowOnUiThread(enabled, lightTheme, targetHwnd);
                            })
                        );
                    }
                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.status = TapStatus::Ok;
                    reply.dllHash = selfKeepAlive->dllHash_;
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                } else if (msg.command == TapCommand::Detach) {
                    LARGE_INTEGER qpc{};
                    ::QueryPerformanceCounter(&qpc);
                    log.Info("Received graceful Detach; restoring all native taskbars and returning to dormant sleep.");
                    selfKeepAlive->watchdog_.Stop();
                    if (currentSessionGen != 0) {
                        selfKeepAlive->RestoreSessionAsync(currentSessionGen, "host-detach", qpc.QuadPart, false);
                        currentSessionGen = 0;
                    }
                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.status = TapStatus::Ok;
                    reply.dllHash = selfKeepAlive->dllHash_;
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                    break;
                } else if (msg.command == TapCommand::ShutdownTap) {
                    LARGE_INTEGER qpc{};
                    ::QueryPerformanceCounter(&qpc);
                    log.Info("Received ShutdownTap (DLL upgrade); restoring all taskbars and stopping pipe server.");
                    selfKeepAlive->shutdownRequested_.store(true);
                    selfKeepAlive->watchdog_.Stop();
                    const std::uint64_t genToStop = (currentSessionGen != 0)
                        ? currentSessionGen
                        : (selfKeepAlive->nextSessionGen_.fetch_add(1) + 1);
                    selfKeepAlive->activeSessionGen_.store(genToStop);
                    selfKeepAlive->RestoreSessionAsync(genToStop, "tap-shutdown", qpc.QuadPart, true);
                    currentSessionGen = 0;

                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.status = TapStatus::Ok;
                    reply.dllHash = selfKeepAlive->dllHash_;
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                    break;
                }
            }

            ::FlushFileBuffers(pipe.Get());
            ::DisconnectNamedPipe(pipe.Get());
        }

        log.Info("Persistent TAP V2 pipe server stopped cleanly.");
    }).detach();
}

void VisualTreeTap::DispatchMountOnUiThread(std::uint64_t sessionGen, std::uint64_t targetHwnd) noexcept {
    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dispatcher = taskbarDispatcher_;
    }
    if (!dispatcher) {
        TapLogger::Instance().Error("DispatchMountOnUiThread: taskbarDispatcher_ is null.");
        return;
    }

    winrt::com_ptr<VisualTreeTap> selfKeepAlive;
    selfKeepAlive.copy_from(this);
    dispatcher.RunAsync(
        winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
        winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, sessionGen, targetHwnd]() {
            selfKeepAlive->MountSurfaceOnUiThread(sessionGen, targetHwnd);
        })
    );
}

void VisualTreeTap::MountSurfaceOnUiThread(std::uint64_t sessionGen, std::uint64_t targetHwnd) noexcept {
    try {
        if (activeSessionGen_.load() != sessionGen || shutdownRequested_.load()) {
            return;
        }

        auto& log = TapLogger::Instance();
        PendingMount pm{};
        bool shadowEnabled = false;
        bool shadowLightTheme = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto pmIt = pendingMounts_.find(targetHwnd);
            if (pmIt == pendingMounts_.end()) {
                return;
            }
            pm = std::move(pmIt->second);
            pendingMounts_.erase(pmIt);
            shadowEnabled = desiredTrayShadow_;
            shadowLightTheme = desiredTrayShadowLightTheme_;
        }

        auto slotIt = slots_.find(targetHwnd);
        const HWND targetWin = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(targetHwnd));
        if (targetWin == nullptr || ::IsWindow(targetWin) == FALSE) {
            std::ostringstream warnMsg;
            warnMsg << "MountSurfaceOnUiThread: taskbar HWND=0x" << std::hex << targetHwnd
                    << " was destroyed before mount dispatched; pruning stale slot.";
            log.Warn(warnMsg.str());
            if (slotIt != slots_.end()) {
                slotIt->second.unloaded = true;
                RestoreSlotOnUiThread(slotIt->second, true);
                slots_.erase(slotIt);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                readySlotKeys_.erase(targetHwnd);
                pendingMounts_.erase(targetHwnd);
            }
            return;
        }
        if (slotIt == slots_.end() || slotIt->second.unloaded || !slotIt->second.backgroundControl || !pm.surfaceHandle) {
            std::ostringstream warnMsg;
            warnMsg << "MountSurfaceOnUiThread: missing/unloaded slot or surface handle for taskbar=0x"
                    << std::hex << targetHwnd;
            log.Warn(warnMsg.str());
            return;
        }

        TaskbarSlot& slot = slotIt->second;

        // Save original Fill/Stroke state once before hiding.
        if (slot.backgroundFill && !slot.savedFillState) {
            slot.originalFillVisibility = slot.backgroundFill.Visibility();
            slot.originalFillOpacity = slot.backgroundFill.Opacity();
            slot.savedFillState = true;
            slot.backgroundFill.Opacity(0.0);
            slot.backgroundFill.Visibility(winrt::Windows::UI::Xaml::Visibility::Collapsed);
        }
        if (slot.backgroundStroke && !slot.savedStrokeState) {
            slot.originalStrokeVisibility = slot.backgroundStroke.Visibility();
            slot.originalStrokeOpacity = slot.backgroundStroke.Opacity();
            slot.savedStrokeState = true;
            slot.backgroundStroke.Opacity(0.0);
            slot.backgroundStroke.Visibility(winrt::Windows::UI::Xaml::Visibility::Collapsed);
        }

        auto hostVisual = winrt::Windows::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(slot.backgroundControl);
        auto compositor = hostVisual.Compositor();

        Microsoft::WRL::ComPtr<::IInspectable> compInsp;
        void* rawComp = nullptr;
        winrt::copy_to_abi(compositor, rawComp);
        compInsp.Attach(static_cast<::IInspectable*>(rawComp));

        Microsoft::WRL::ComPtr<ABI::Windows::UI::Composition::ICompositorInterop> interop;
        const HRESULT hrQi = compInsp.As(&interop);
        if (FAILED(hrQi) || !interop) {
            log.Error("MountSurfaceOnUiThread: QI ICompositorInterop failed -> " + TapLogger::FormatHResult(hrQi));
            return;
        }

        Microsoft::WRL::ComPtr<ABI::Windows::UI::Composition::ICompositionSurface> abiSurface;
        const HRESULT hrSurf = interop->CreateCompositionSurfaceForHandle(pm.surfaceHandle.Get(), abiSurface.GetAddressOf());
        if (FAILED(hrSurf) || !abiSurface) {
            log.Error("CreateCompositionSurfaceForHandle failed -> " + TapLogger::FormatHResult(hrSurf));
            return;
        }

        winrt::Windows::UI::Composition::ICompositionSurface surface{nullptr};
        winrt::copy_from_abi(surface, abiSurface.Get());

        auto brush = compositor.CreateSurfaceBrush(surface);
        brush.Stretch(winrt::Windows::UI::Composition::CompositionStretch::Fill);

        float targetW = pm.logicalWidth;
        float targetH = pm.logicalHeight;
        auto fe = slot.backgroundControl.try_as<winrt::Windows::UI::Xaml::FrameworkElement>();
        if (fe) {
            if (fe.ActualWidth() > 0.0) {
                targetW = static_cast<float>(fe.ActualWidth());
            }
            if (fe.ActualHeight() > 0.0) {
                targetH = static_cast<float>(fe.ActualHeight());
            }
        }
        targetW = std::max(1.0f, targetW);
        targetH = std::max(1.0f, targetH);

        auto sprite = compositor.CreateSpriteVisual();
        sprite.Brush(brush);
        sprite.RelativeSizeAdjustment(winrt::Windows::Foundation::Numerics::float2{0.0f, 0.0f});
        sprite.Size(winrt::Windows::Foundation::Numerics::float2{targetW, targetH});
        sprite.Offset(winrt::Windows::Foundation::Numerics::float3{0.0f, 0.0f, 0.0f});
        sprite.IsVisible(pm.visible);

        if (fe) {
            if (slot.hasSizeChangedToken) {
                fe.SizeChanged(slot.sizeChangedToken);
                slot.hasSizeChangedToken = false;
            }
            if (slot.hasUnloadedToken) {
                fe.Unloaded(slot.unloadedToken);
                slot.hasUnloadedToken = false;
            }
            winrt::com_ptr<VisualTreeTap> selfKeepAlive;
            selfKeepAlive.copy_from(this);
            slot.sizeChangedToken = fe.SizeChanged(
                [selfKeepAlive, targetHwnd](
                    const winrt::Windows::Foundation::IInspectable&,
                    const winrt::Windows::UI::Xaml::SizeChangedEventArgs& args
                ) {
                    auto it = selfKeepAlive->slots_.find(targetHwnd);
                    if (it != selfKeepAlive->slots_.end() && !it->second.unloaded && it->second.mountedSprite) {
                        const auto sz = args.NewSize();
                        if (sz.Width > 0.0f && sz.Height > 0.0f) {
                            const auto prev = it->second.mountedSprite.Size();
                            if (std::fabs(prev.x - sz.Width) > 0.25f || std::fabs(prev.y - sz.Height) > 0.25f) {
                                it->second.mountedSprite.Size(
                                    winrt::Windows::Foundation::Numerics::float2{sz.Width, sz.Height}
                                );
                                std::ostringstream oss;
                                oss << "FrameworkElement.SizeChanged synced taskbar=0x" << std::hex << targetHwnd
                                    << std::dec << " SpriteVisual: "
                                    << prev.x << "x" << prev.y << " -> " << sz.Width << "x" << sz.Height;
                                TapLogger::Instance().Info(oss.str());
                            }
                        }
                    }
                }
            );
            slot.hasSizeChangedToken = true;

            slot.unloadedToken = fe.Unloaded(
                [selfKeepAlive, targetHwnd](
                    const winrt::Windows::Foundation::IInspectable&,
                    const winrt::Windows::UI::Xaml::RoutedEventArgs&
                ) {
                    std::ostringstream oss;
                    oss << "Taskbar BackgroundControl.Unloaded fired for taskbar=0x" << std::hex << targetHwnd
                        << "; clearing slot safely to prevent dangling WinRT references.";
                    TapLogger::Instance().Warn(oss.str());
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        selfKeepAlive->readySlotKeys_.erase(targetHwnd);
                        selfKeepAlive->pendingMounts_.erase(targetHwnd);
                    }
                    auto it = selfKeepAlive->slots_.find(targetHwnd);
                    if (it != selfKeepAlive->slots_.end()) {
                        it->second.unloaded = true;
                        selfKeepAlive->RestoreSlotOnUiThread(it->second, true);
                        selfKeepAlive->slots_.erase(it);
                    }
                }
            );
            slot.hasUnloadedToken = true;
        }

        auto rootContainer = compositor.CreateContainerVisual();
        rootContainer.Children().InsertAtBottom(sprite);

        auto shadowContainer = compositor.CreateContainerVisual();
        shadowContainer.IsVisible(pm.visible && shadowEnabled);
        rootContainer.Children().InsertAtTop(shadowContainer);

        winrt::Windows::UI::Xaml::Hosting::ElementCompositionPreview::SetElementChildVisual(slot.backgroundControl, rootContainer);

        slot.mountedSurface = surface;
        slot.mountedBrush = brush;
        slot.mountedSprite = sprite;
        slot.rootContainer = rootContainer;
        slot.trayShadowContainer = shadowContainer;
        slot.isMounted = true;
        slot.desiredVisible = pm.visible;
        slot.trayShadowEnabled = shadowEnabled;
        slot.trayShadowLightTheme = shadowLightTheme;
        slot.lastTrayShadowSignature = 0;

        if (slot.systemTrayFrame) {
            if (auto trayFe = slot.systemTrayFrame.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                if (slot.hasTrayLayoutUpdatedToken) {
                    trayFe.LayoutUpdated(slot.trayLayoutUpdatedToken);
                    slot.hasTrayLayoutUpdatedToken = false;
                }
                winrt::com_ptr<VisualTreeTap> selfKeepAlive;
                selfKeepAlive.copy_from(this);
                slot.trayLayoutUpdatedToken = trayFe.LayoutUpdated(
                    [selfKeepAlive, targetHwnd](
                        const winrt::Windows::Foundation::IInspectable&,
                        const winrt::Windows::Foundation::IInspectable&
                    ) {
                        auto it = selfKeepAlive->slots_.find(targetHwnd);
                        if (it != selfKeepAlive->slots_.end() &&
                            !it->second.unloaded &&
                            it->second.isMounted &&
                            it->second.trayShadowEnabled) {
                            selfKeepAlive->RebuildTrayShadowsForSlotOnUiThread(it->second, false);
                        }
                    }
                );
                slot.hasTrayLayoutUpdatedToken = true;
            }
        }

        if (slot.trayShadowEnabled) {
            RebuildTrayShadowsForSlotOnUiThread(slot, true);
        }

        const auto hvSize = hostVisual.Size();
        std::ostringstream oss;
        oss << "Mounted cross-process SpriteVisual for taskbar=0x" << std::hex << targetHwnd
            << std::dec << (slot.isPrimary ? " [Primary]" : " [Secondary]")
            << " (gen=" << sessionGen
            << ", visible=" << (pm.visible ? "true" : "false")
            << ", spriteSize=" << targetW << "x" << targetH
            << ", hostVisualSize=" << hvSize.x << "x" << hvSize.y << ")";
        log.Info(oss.str());
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Error(
            "MountSurfaceOnUiThread winrt exception: " + TapLogger::FormatHResult(ex.code()) +
            " msg=" + TapLogger::WideToUtf8(ex.message())
        );
    } catch (...) {
        TapLogger::Instance().Error("MountSurfaceOnUiThread unknown exception.");
    }
}

void VisualTreeTap::UnmountSlotOnUiThread(std::uint64_t targetHwnd) noexcept {
    auto it = slots_.find(targetHwnd);
    if (it == slots_.end()) {
        return;
    }
    const HWND hwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(targetHwnd));
    const bool hwndAlive = (hwnd != nullptr && ::IsWindow(hwnd) != FALSE);
    const bool releaseAndErase = !hwndAlive || it->second.unloaded;

    RestoreSlotOnUiThread(it->second, releaseAndErase);
    if (releaseAndErase) {
        slots_.erase(it);
        std::lock_guard<std::mutex> lock(mutex_);
        readySlotKeys_.erase(targetHwnd);
        pendingMounts_.erase(targetHwnd);
    }

    std::ostringstream oss;
    oss << "Unmounted & restored single taskbar slot 0x" << std::hex << targetHwnd
        << std::dec << (releaseAndErase ? " (window destroyed -> released & pruned)" : " (kept dormant)");
    TapLogger::Instance().Info(oss.str());
}

void VisualTreeTap::SyncSpriteSizeOnUiThread(
    std::uint64_t sessionGen,
    std::uint64_t targetHwnd,
    float fallbackW,
    float fallbackH
) noexcept {
    try {
        if (activeSessionGen_.load() != sessionGen || shutdownRequested_.load()) {
            return;
        }
        auto it = slots_.find(targetHwnd);
        if (it == slots_.end() || it->second.unloaded || !it->second.mountedSprite || !it->second.backgroundControl) {
            std::ostringstream oss;
            oss << "SyncSpriteSizeOnUiThread: slot 0x" << std::hex << targetHwnd << " is not mounted.";
            TapLogger::Instance().Warn(oss.str());
            return;
        }

        TaskbarSlot& slot = it->second;
        float targetW = fallbackW;
        float targetH = fallbackH;
        if (auto fe = slot.backgroundControl.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
            if (fe.ActualWidth() > 0.0) {
                targetW = static_cast<float>(fe.ActualWidth());
            }
            if (fe.ActualHeight() > 0.0) {
                targetH = static_cast<float>(fe.ActualHeight());
            }
        }
        targetW = std::max(1.0f, targetW);
        targetH = std::max(1.0f, targetH);

        const auto prev = slot.mountedSprite.Size();
        if (std::fabs(prev.x - targetW) > 0.25f || std::fabs(prev.y - targetH) > 0.25f) {
            slot.mountedSprite.Size(winrt::Windows::Foundation::Numerics::float2{targetW, targetH});
            std::ostringstream oss;
            oss << "SyncSize updated taskbar=0x" << std::hex << targetHwnd
                << std::dec << " SpriteVisual: " << prev.x << "x" << prev.y
                << " -> " << targetW << "x" << targetH
                << " (hostHint=" << fallbackW << "x" << fallbackH << ")";
            TapLogger::Instance().Info(oss.str());
        }
        if (slot.trayShadowEnabled) {
            RebuildTrayShadowsForSlotOnUiThread(slot, false);
        }
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("SyncSpriteSizeOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("SyncSpriteSizeOnUiThread unknown exception.");
    }
}

void VisualTreeTap::SetVisualVisibleOnUiThread(bool visible, std::uint64_t targetHwnd) noexcept {
    try {
        auto applySlot = [&](TaskbarSlot& slot) {
            if (slot.unloaded) {
                return;
            }
            slot.desiredVisible = visible;
            if (slot.mountedSprite) {
                slot.mountedSprite.IsVisible(visible);
            }
            if (slot.trayShadowContainer) {
                slot.trayShadowContainer.IsVisible(visible && slot.trayShadowEnabled);
            }
        };

        if (targetHwnd == 0) {
            for (auto& [key, slot] : slots_) {
                applySlot(slot);
            }
        } else {
            auto it = slots_.find(targetHwnd);
            if (it != slots_.end()) {
                applySlot(it->second);
            }
        }
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("SetVisualVisibleOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("SetVisualVisibleOnUiThread unknown exception.");
    }
}

void VisualTreeTap::ClearTrayShadowsForSlotOnUiThread(TaskbarSlot& slot) noexcept {
    try {
        if (slot.trayShadowContainer) {
            slot.trayShadowContainer.Children().RemoveAll();
            slot.trayShadowContainer.IsVisible(false);
        }
        slot.lastTrayShadowSignature = 0;
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("ClearTrayShadowsForSlotOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("ClearTrayShadowsForSlotOnUiThread unknown exception.");
    }
}

void VisualTreeTap::SetTrayShadowOnUiThread(bool enabled, bool lightTheme, std::uint64_t targetHwnd) noexcept {
    try {
        auto applySlot = [&](TaskbarSlot& slot) {
            if (slot.unloaded) {
                return;
            }
            const bool changed = (slot.trayShadowEnabled != enabled) || (slot.trayShadowLightTheme != lightTheme);
            slot.trayShadowEnabled = enabled;
            slot.trayShadowLightTheme = lightTheme;
            if (!slot.isMounted || !slot.trayShadowContainer) {
                return;
            }
            if (!enabled) {
                ClearTrayShadowsForSlotOnUiThread(slot);
                return;
            }
            RebuildTrayShadowsForSlotOnUiThread(slot, changed);
        };

        if (targetHwnd == 0) {
            for (auto& [key, slot] : slots_) {
                applySlot(slot);
            }
        } else {
            auto it = slots_.find(targetHwnd);
            if (it != slots_.end()) {
                applySlot(it->second);
            }
        }
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("SetTrayShadowOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("SetTrayShadowOnUiThread unknown exception.");
    }
}

void VisualTreeTap::RebuildTrayShadowsForSlotOnUiThread(TaskbarSlot& slot, bool forceRebuild) noexcept {
    try {
        if (slot.unloaded || !slot.isMounted || !slot.trayShadowEnabled ||
            !slot.trayShadowContainer || !slot.backgroundControl || !slot.systemTrayFrame) {
            return;
        }

        struct ShadowTarget {
            winrt::Windows::UI::Xaml::Controls::TextBlock textBlock{nullptr};
            winrt::Windows::UI::Xaml::Controls::Image image{nullptr};
            float x = 0.0f;
            float y = 0.0f;
            float w = 0.0f;
            float h = 0.0f;
            float rotDeg = 0.0f;
            bool symmetricRectShadow = false;
        };

        std::vector<ShadowTarget> targets;
        targets.reserve(24);

        struct WalkNode {
            winrt::Windows::UI::Xaml::DependencyObject obj{nullptr};
            int depth = 0;
        };
        std::vector<WalkNode> stack;
        stack.reserve(64);
        stack.push_back(WalkNode{slot.systemTrayFrame, 0});

        int visited = 0;
        while (!stack.empty() && visited < 512) {
            WalkNode cur = std::move(stack.back());
            stack.pop_back();
            ++visited;

            if (!cur.obj || cur.depth > 24) {
                continue;
            }

            if (auto uie = cur.obj.try_as<winrt::Windows::UI::Xaml::UIElement>()) {
                if (uie.Visibility() == winrt::Windows::UI::Xaml::Visibility::Collapsed ||
                    uie.Opacity() <= 0.05) {
                    continue;
                }
            }
            if (auto fe = cur.obj.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                const auto name = fe.Name();
                if (name == L"Underlay" || name == L"AccentOverlay") {
                    continue;
                }
            }

            auto tb = cur.obj.try_as<winrt::Windows::UI::Xaml::Controls::TextBlock>();
            auto img = tb ? winrt::Windows::UI::Xaml::Controls::Image{nullptr}
                          : cur.obj.try_as<winrt::Windows::UI::Xaml::Controls::Image>();
            if (tb || img) {
                auto fe = cur.obj.try_as<winrt::Windows::UI::Xaml::FrameworkElement>();
                auto uie = cur.obj.try_as<winrt::Windows::UI::Xaml::UIElement>();
                if (fe && uie) {
                    const float w = static_cast<float>(fe.ActualWidth());
                    const float h = static_cast<float>(fe.ActualHeight());
                    if (w >= 2.0f && h >= 2.0f && w <= 400.0f && h <= 120.0f) {
                        const auto xform = uie.TransformToVisual(slot.backgroundControl);
                        const auto p0 = xform.TransformPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f});
                        const auto px = xform.TransformPoint(winrt::Windows::Foundation::Point{w, 0.0f});
                        const auto p1 = xform.TransformPoint(winrt::Windows::Foundation::Point{w, h});
                        const float centerX = (p0.X + p1.X) * 0.5f;
                        const float centerY = (p0.Y + p1.Y) * 0.5f;
                        const float rotDeg = std::atan2(px.Y - p0.Y, px.X - p0.X) * 57.2957795f;
                        const float baseX = centerX - w * 0.5f;
                        const float baseY = centerY - h * 0.5f;
                        if (baseX >= -16.0f && baseY >= -16.0f && baseX < 16384.0f && baseY < 512.0f) {
                            ShadowTarget st{};
                            st.textBlock = tb;
                            st.image = img;
                            st.x = baseX;
                            st.y = baseY;
                            st.w = w;
                            st.h = h;
                            st.rotDeg = (std::fabs(rotDeg) > 0.5f) ? rotDeg : 0.0f;

                            // The Win11 tray overflow chevron (Segoe Fluent Icons 0xE971/0xE972/0xE70E/0xE70D)
                            // rotates 180° via animation when toggling the flyout, but LayoutUpdated only
                            // fires at the start of the transition (leaving the alpha-mask shadow reversed).
                            // Use a symmetric soft rectangular shadow covering both up/down chevron areas.
                            if (tb) {
                                const auto txt = tb.Text();
                                if (txt.size() == 1) {
                                    const wchar_t ch = txt[0];
                                    if (ch == 0xE971 || ch == 0xE972 || ch == 0xE70E || ch == 0xE70D) {
                                        st.symmetricRectShadow = true;
                                        st.rotDeg = 0.0f;
                                    }
                                }
                            }

                            // In Win11 taskbar clock, TimeInnerTextBlock uses
                            // HorizontalAlignment=Stretch + TextAlignment=Right inside a
                            // StackPanel sized to the wider DateInnerTextBlock. While
                            // ActualWidth shrinks to the glyph width, GetAlphaMask() returns
                            // a Uniform-stretched brush backed by the full layout slot width
                            // with right-aligned text. Expand the shadow SpriteVisual width to
                            // the full layout slot so the mask renders at 1:1 scale aligned
                            // with the actual glyphs.
                            if (tb && tb.HorizontalAlignment() == winrt::Windows::UI::Xaml::HorizontalAlignment::Stretch) {
                                const auto textAlign = tb.TextAlignment();
                                if (textAlign == winrt::Windows::UI::Xaml::TextAlignment::Right ||
                                    textAlign == winrt::Windows::UI::Xaml::TextAlignment::Center) {
                                    if (auto parent = winrt::Windows::UI::Xaml::Media::VisualTreeHelper::GetParent(tb)) {
                                        if (auto parentFe = parent.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                                            const float parentW = static_cast<float>(parentFe.ActualWidth());
                                            if (parentW > w + 0.5f) {
                                                const auto m = tb.Margin();
                                                double padL = 0.0;
                                                double padR = 0.0;
                                                if (auto sp = parent.try_as<winrt::Windows::UI::Xaml::Controls::StackPanel>()) {
                                                    const auto p = sp.Padding();
                                                    padL = p.Left;
                                                    padR = p.Right;
                                                } else if (auto gr = parent.try_as<winrt::Windows::UI::Xaml::Controls::Grid>()) {
                                                    const auto p = gr.Padding();
                                                    padL = p.Left;
                                                    padR = p.Right;
                                                } else if (auto bd = parent.try_as<winrt::Windows::UI::Xaml::Controls::Border>()) {
                                                    const auto p = bd.Padding();
                                                    padL = p.Left;
                                                    padR = p.Right;
                                                }
                                                const auto localXf = uie.TransformToVisual(parentFe);
                                                const auto localPt = localXf.TransformPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f});
                                                const float slotW = parentW - static_cast<float>(padL + padR + m.Left + m.Right);
                                                if (localPt.X <= static_cast<float>(padL + m.Left) + 0.5f && slotW > w + 0.5f) {
                                                    st.w = slotW;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                            targets.push_back(std::move(st));
                        }
                    }
                }
                continue;
            }

            const std::int32_t childCount = winrt::Windows::UI::Xaml::Media::VisualTreeHelper::GetChildrenCount(cur.obj);
            for (std::int32_t i = childCount - 1; i >= 0; --i) {
                auto child = winrt::Windows::UI::Xaml::Media::VisualTreeHelper::GetChild(cur.obj, i);
                if (child) {
                    stack.push_back(WalkNode{std::move(child), cur.depth + 1});
                }
            }
        }

        std::uint64_t sig = 14695981039346656037ull;
        auto mix = [&](std::uint64_t v) {
            sig ^= v;
            sig *= 1099511628211ull;
        };
        mix(slot.trayShadowLightTheme ? 1ull : 0ull);
        mix(static_cast<std::uint64_t>(targets.size()));
        for (const auto& t : targets) {
            mix(static_cast<std::uint64_t>(t.textBlock ? (t.symmetricRectShadow ? 3 : 1) : 2));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.x * 2.0f))));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.y * 2.0f))));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.w * 2.0f))));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.h * 2.0f))));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.rotDeg))));
        }

        if (!forceRebuild && sig == slot.lastTrayShadowSignature) {
            return;
        }

        slot.trayShadowContainer.Children().RemoveAll();
        auto compositor = slot.trayShadowContainer.Compositor();

        const winrt::Windows::UI::Color shadowColor = slot.trayShadowLightTheme
            ? winrt::Windows::UI::ColorHelper::FromArgb(255, 255, 255, 255)
            : winrt::Windows::UI::ColorHelper::FromArgb(255, 10, 14, 22);
        const float blurRadius = slot.trayShadowLightTheme ? 6.0f : 5.5f;
        const float opacity = slot.trayShadowLightTheme ? 0.78f : 0.62f;
        const winrt::Windows::Foundation::Numerics::float3 offset = slot.trayShadowLightTheme
            ? winrt::Windows::Foundation::Numerics::float3{0.0f, 0.0f, 0.0f}
            : winrt::Windows::Foundation::Numerics::float3{0.0f, 0.6f, 0.0f};

        std::size_t tbCount = 0;
        std::size_t imgCount = 0;
        for (const auto& t : targets) {
            if (t.symmetricRectShadow) {
                const float side = std::clamp(std::min(t.w, t.h) * 0.56f, 6.0f, 14.0f);
                const float rx = t.x + (t.w - side) * 0.5f;
                const float ry = t.y + (t.h - side) * 0.5f;

                auto shadow = compositor.CreateDropShadow();
                shadow.Color(shadowColor);
                shadow.BlurRadius(blurRadius * 1.45f);
                shadow.Opacity(opacity * 0.24f);
                shadow.Offset(winrt::Windows::Foundation::Numerics::float3{0.0f, 0.0f, 0.0f});

                auto sv = compositor.CreateSpriteVisual();
                sv.Size(winrt::Windows::Foundation::Numerics::float2{side, side});
                sv.Offset(winrt::Windows::Foundation::Numerics::float3{rx, ry, 0.0f});
                sv.Shadow(shadow);
                slot.trayShadowContainer.Children().InsertAtTop(sv);

                ++tbCount;
                continue;
            }

            winrt::Windows::UI::Composition::CompositionBrush mask{nullptr};
            if (t.textBlock) {
                mask = t.textBlock.GetAlphaMask();
            } else if (t.image) {
                mask = t.image.GetAlphaMask();
            }
            if (!mask) {
                continue;
            }

            auto shadow = compositor.CreateDropShadow();
            shadow.Mask(mask);
            shadow.Color(shadowColor);
            shadow.BlurRadius(blurRadius);
            shadow.Opacity(opacity);
            shadow.Offset(offset);

            auto sv = compositor.CreateSpriteVisual();
            sv.Size(winrt::Windows::Foundation::Numerics::float2{t.w, t.h});
            sv.Offset(winrt::Windows::Foundation::Numerics::float3{t.x, t.y, 0.0f});
            if (std::fabs(t.rotDeg) > 0.5f) {
                sv.CenterPoint(winrt::Windows::Foundation::Numerics::float3{t.w * 0.5f, t.h * 0.5f, 0.0f});
                sv.RotationAngleInDegrees(t.rotDeg);
            }
            sv.Shadow(shadow);
            slot.trayShadowContainer.Children().InsertAtTop(sv);

            if (t.textBlock) {
                ++tbCount;
            } else {
                ++imgCount;
            }
        }

        slot.trayShadowContainer.IsVisible(slot.desiredVisible && slot.trayShadowEnabled);
        slot.lastTrayShadowSignature = sig;

        std::ostringstream oss;
        oss << "Tray shadows rebuilt for taskbar=0x" << std::hex << slot.taskbarHwnd
            << std::dec << " (total=" << (tbCount + imgCount)
            << ", textBlocks=" << tbCount
            << ", images=" << imgCount
            << ", lightTheme=" << (slot.trayShadowLightTheme ? 1 : 0) << ")";
        TapLogger::Instance().Info(oss.str());
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("RebuildTrayShadowsForSlotOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("RebuildTrayShadowsForSlotOnUiThread unknown exception.");
    }
}

void VisualTreeTap::RestoreSlotOnUiThread(TaskbarSlot& slot, bool releaseTargets) noexcept {
    try {
        if (slot.systemTrayFrame && slot.hasTrayLayoutUpdatedToken) {
            if (auto trayFe = slot.systemTrayFrame.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                trayFe.LayoutUpdated(slot.trayLayoutUpdatedToken);
            }
            slot.hasTrayLayoutUpdatedToken = false;
        }
        ClearTrayShadowsForSlotOnUiThread(slot);

        if (slot.backgroundControl) {
            if (auto fe = slot.backgroundControl.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                if (slot.hasSizeChangedToken) {
                    fe.SizeChanged(slot.sizeChangedToken);
                    slot.hasSizeChangedToken = false;
                }
                if (slot.hasUnloadedToken) {
                    fe.Unloaded(slot.unloadedToken);
                    slot.hasUnloadedToken = false;
                }
            }
            winrt::Windows::UI::Xaml::Hosting::ElementCompositionPreview::SetElementChildVisual(slot.backgroundControl, nullptr);
        }
        slot.trayShadowContainer = nullptr;
        slot.rootContainer = nullptr;
        slot.mountedSprite = nullptr;
        slot.mountedBrush = nullptr;
        slot.mountedSurface = nullptr;
        slot.isMounted = false;
        slot.trayShadowEnabled = false;
        slot.lastTrayShadowSignature = 0;

        if (!slot.unloaded) {
            if (slot.backgroundFill && slot.savedFillState) {
                slot.backgroundFill.Opacity(slot.originalFillOpacity);
                slot.backgroundFill.Visibility(slot.originalFillVisibility);
                slot.savedFillState = false;
            }
            if (slot.backgroundStroke && slot.savedStrokeState) {
                slot.backgroundStroke.Opacity(slot.originalStrokeOpacity);
                slot.backgroundStroke.Visibility(slot.originalStrokeVisibility);
                slot.savedStrokeState = false;
            }
        }

        if (releaseTargets) {
            slot.backgroundControl = nullptr;
            slot.backgroundFill = nullptr;
            slot.backgroundStroke = nullptr;
            slot.systemTrayFrame = nullptr;
        }
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("RestoreSlotOnUiThread winrt exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("RestoreSlotOnUiThread unknown exception.");
    }
}

void VisualTreeTap::RestoreSessionAsync(
    std::uint64_t sessionGen,
    const char* reason,
    std::int64_t triggerQpc,
    bool releaseTargetsAndTeardown
) noexcept {
    std::uint64_t expected = sessionGen;
    if (sessionGen == 0 || !activeSessionGen_.compare_exchange_strong(expected, 0)) {
        if (!releaseTargetsAndTeardown) {
            return;
        }
    }

    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dispatcher = taskbarDispatcher_;
        pendingMounts_.clear();
    }

    if (!dispatcher) {
        return;
    }

    winrt::com_ptr<VisualTreeTap> selfKeepAlive;
    selfKeepAlive.copy_from(this);
    std::string reasonCopy(reason);
    try {
        if (dispatcher.HasThreadAccess()) {
            RestoreTaskbarOnUiThread(reasonCopy.c_str(), triggerQpc, releaseTargetsAndTeardown);
        } else {
            dispatcher.RunAsync(
                winrt::Windows::UI::Core::CoreDispatcherPriority::High,
                winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, reasonCopy, triggerQpc, releaseTargetsAndTeardown]() {
                    selfKeepAlive->RestoreTaskbarOnUiThread(reasonCopy.c_str(), triggerQpc, releaseTargetsAndTeardown);
                })
            );
        }
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Error("RestoreSessionAsync dispatch failed: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Error("RestoreSessionAsync dispatch unknown exception.");
    }
}

void VisualTreeTap::RestoreTaskbarOnUiThread(
    const char* reason,
    std::int64_t triggerQpc,
    bool releaseTargets
) noexcept {
    try {
        auto& log = TapLogger::Instance();
        const std::size_t slotCount = slots_.size();

        for (auto& [key, slot] : slots_) {
            RestoreSlotOnUiThread(slot, releaseTargets);
        }

        if (releaseTargets) {
            slots_.clear();
            visualTreeService_ = nullptr;
            xamlDiagnostics_ = nullptr;
            std::lock_guard<std::mutex> lock(mutex_);
            readySlotKeys_.clear();
            pendingMounts_.clear();
            taskbarDispatcher_ = nullptr;
        }

        const double elapsedMs = ElapsedMsSinceQpc(triggerQpc);
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2)
            << "All " << slotCount << " native taskbar(s) restored cleanly (reason=" << reason
            << ", recoveryLatency=" << elapsedMs << " ms, dormant="
            << (releaseTargets ? "false" : "true") << ").";
        log.Info(oss.str());
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Error(
            "RestoreTaskbarOnUiThread winrt exception: " + TapLogger::FormatHResult(ex.code())
        );
    } catch (...) {
        TapLogger::Instance().Error("RestoreTaskbarOnUiThread unknown exception.");
    }
}

void LogTaskbarHwndsInExplorer() noexcept {
    try {
        auto& log = TapLogger::Instance();
        const DWORD selfPid = ::GetCurrentProcessId();
        struct EnumCtx {
            DWORD pid = 0;
            int count = 0;
        } ctx{selfPid, 0};

        ::EnumWindows(
            [](HWND hwnd, LPARAM lParam) -> BOOL {
                auto* c = reinterpret_cast<EnumCtx*>(lParam);
                DWORD pid = 0;
                ::GetWindowThreadProcessId(hwnd, &pid);
                if (pid != c->pid) {
                    return TRUE;
                }
                wchar_t cls[128]{};
                if (::GetClassNameW(hwnd, cls, 128) <= 0) {
                    return TRUE;
                }
                const std::wstring clsStr(cls);
                if (clsStr != L"Shell_TrayWnd" && clsStr != L"Shell_SecondaryTrayWnd") {
                    return TRUE;
                }
                ++c->count;

                RECT rc{};
                ::GetWindowRect(hwnd, &rc);
                const UINT dpi = ::GetDpiForWindow(hwnd);
                const float scale = (dpi > 0) ? (static_cast<float>(dpi) / 96.0f) : 1.0f;
                const HMONITOR mon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
                MONITORINFOEXW mi{};
                mi.cbSize = sizeof(mi);
                std::string devName = "<unknown>";
                RECT monRc{};
                if (mon != nullptr && ::GetMonitorInfoW(mon, &mi)) {
                    devName = TapLogger::WideToUtf8(mi.szDevice);
                    monRc = mi.rcMonitor;
                }

                std::ostringstream oss;
                oss << "[TASKBAR-HWND #" << c->count << "] class=" << TapLogger::WideToUtf8(clsStr)
                    << " hwnd=0x" << std::hex << reinterpret_cast<std::uintptr_t>(hwnd)
                    << " hmon=0x" << reinterpret_cast<std::uintptr_t>(mon)
                    << std::dec << " dev=\"" << devName << "\""
                    << " rect=(" << rc.left << "," << rc.top << "," << rc.right << "," << rc.bottom << ")"
                    << " px=" << (rc.right - rc.left) << "x" << (rc.bottom - rc.top)
                    << " dpi=" << dpi << " scale=" << std::fixed << std::setprecision(2) << scale
                    << " logical=" << (static_cast<float>(rc.right - rc.left) / scale)
                    << "x" << (static_cast<float>(rc.bottom - rc.top) / scale)
                    << " monRect=(" << monRc.left << "," << monRc.top << "," << monRc.right << "," << monRc.bottom << ")";

                HWND bridge = ::FindWindowExW(hwnd, nullptr, L"Windows.UI.Composition.DesktopWindowContentBridge", nullptr);
                if (bridge != nullptr) {
                    RECT brc{};
                    ::GetWindowRect(bridge, &brc);
                    oss << " bridgeHwnd=0x" << std::hex << reinterpret_cast<std::uintptr_t>(bridge)
                        << std::dec << " bridgeRect=(" << brc.left << "," << brc.top << "," << brc.right << "," << brc.bottom << ")";
                }
                TapLogger::Instance().Info(oss.str());
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx)
        );
        log.Info("[TASKBAR-HWND] Total explorer taskbar HWNDs enumerated: " + std::to_string(ctx.count));
    } catch (...) {
        TapLogger::Instance().Warn("LogTaskbarHwndsInExplorer exception.");
    }
}

void VisualTreeTap::ProbeDispatcherAndApp() noexcept {
    try {
        auto& log = TapLogger::Instance();
        LogTaskbarHwndsInExplorer();
        winrt::com_ptr<IXamlDiagnostics> diag;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            diag = xamlDiagnostics_;
        }
        if (!diag) {
            return;
        }

        Microsoft::WRL::ComPtr<::IInspectable> dispatcher;
        const HRESULT hrDisp = diag->GetDispatcher(dispatcher.GetAddressOf());
        log.Info(
            "IXamlDiagnostics::GetDispatcher -> " + TapLogger::FormatHResult(hrDisp) +
            " class=" + GetInspectableClassName(dispatcher.Get())
        );

        Microsoft::WRL::ComPtr<::IInspectable> uiLayer;
        const HRESULT hrLayer = diag->GetUiLayer(uiLayer.GetAddressOf());
        log.Info(
            "IXamlDiagnostics::GetUiLayer -> " + TapLogger::FormatHResult(hrLayer) +
            " class=" + GetInspectableClassName(uiLayer.Get())
        );

        Microsoft::WRL::ComPtr<::IInspectable> app;
        const HRESULT hrApp = diag->GetApplication(app.GetAddressOf());
        log.Info(
            "IXamlDiagnostics::GetApplication -> " + TapLogger::FormatHResult(hrApp) +
            " class=" + GetInspectableClassName(app.Get())
        );
    } catch (...) {
        TapLogger::Instance().Warn("ProbeDispatcherAndApp exception.");
    }
}

void VisualTreeTap::ProbeInspectableOnUiThread(
    InstanceHandle handle,
    const std::string& typeName,
    const std::string& elemName
) noexcept {
    try {
        winrt::com_ptr<IXamlDiagnostics> diag;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            diag = xamlDiagnostics_;
        }
        if (!diag) {
            return;
        }

        Microsoft::WRL::ComPtr<::IInspectable> inspectable;
        const HRESULT hrGet = diag->GetIInspectableFromHandle(handle, inspectable.GetAddressOf());
        if (FAILED(hrGet) || !inspectable) {
            return;
        }

        const std::string runtimeClass = GetInspectableClassName(inspectable.Get());

        // Check if this handle itself implements IDesktopWindowXamlSourceNative
        {
            Microsoft::WRL::ComPtr<IDesktopWindowXamlSourceNative> dwxsNative;
            if (SUCCEEDED(inspectable.As(&dwxsNative)) && dwxsNative) {
                HWND islandHwnd = nullptr;
                const HRESULT hrHwnd = dwxsNative->get_WindowHandle(&islandHwnd);
                std::ostringstream oss;
                oss << "[DWXS-NATIVE] handle=0x" << std::hex << handle
                    << " type=\"" << typeName << "\" class=\"" << runtimeClass << "\""
                    << " get_WindowHandle -> " << TapLogger::FormatHResult(hrHwnd)
                    << " islandHwnd=0x" << reinterpret_cast<std::uintptr_t>(islandHwnd)
                    << " parentHwnd=0x" << reinterpret_cast<std::uintptr_t>(islandHwnd ? ::GetParent(islandHwnd) : nullptr);
                TapLogger::Instance().Info(oss.str());
            }
        }

        winrt::Windows::Foundation::IInspectable wfInspectable{nullptr};
        winrt::copy_from_abi(wfInspectable, inspectable.Get());

        auto uiElement = wfInspectable.try_as<winrt::Windows::UI::Xaml::UIElement>();
        if (!uiElement) {
            if (runtimeClass.find("Microsoft.UI.Xaml") != std::string::npos) {
                std::lock_guard<std::mutex> lock(mutex_);
                detectedCompositor_ = "Microsoft.UI.Xaml / WinAppSDK (runtimeClass=" + runtimeClass + ")";
            }
            return;
        }

        auto dispatcher = uiElement.Dispatcher();
        auto inspectBody = [this, handle, typeName, uiElement, elemName, runtimeClass]() {
            try {
                auto& innerLog = TapLogger::Instance();
                std::ostringstream detail;
                detail << "[UI-THREAD PROBE] handle=0x" << std::hex << handle
                       << std::dec << " type=\"" << typeName << "\""
                       << " name=\"" << elemName << "\" class=\"" << runtimeClass << "\"";
                if (auto fe = uiElement.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                    detail << " ActualSize=" << std::fixed << std::setprecision(2)
                           << fe.ActualWidth() << "x" << fe.ActualHeight()
                           << " Opacity=" << fe.Opacity()
                           << " Visibility=" << static_cast<int>(fe.Visibility());
                }

                const auto offset = uiElement.ActualOffset();
                detail << " ActualOffset=(" << std::fixed << std::setprecision(2)
                       << offset.x << "," << offset.y << ")";

                try {
                    auto xf = uiElement.TransformToVisual(nullptr);
                    if (xf) {
                        const auto pt = xf.TransformPoint({0.0f, 0.0f});
                        detail << " ToRoot=(" << pt.X << "," << pt.Y << ")";
                    }
                } catch (...) {
                }

                try {
                    auto xamlRoot = uiElement.XamlRoot();
                    if (xamlRoot) {
                        const auto rootSize = xamlRoot.Size();
                        const double scale = xamlRoot.RasterizationScale();
                        const auto rootAbi = reinterpret_cast<std::uintptr_t>(winrt::get_abi(xamlRoot));
                        detail << " XamlRoot=0x" << std::hex << rootAbi
                               << std::dec << " rootSize=" << rootSize.Width << "x" << rootSize.Height
                               << " scale=" << scale;
                        if (auto rootContent = xamlRoot.Content()) {
                            const auto contentAbi = reinterpret_cast<std::uintptr_t>(winrt::get_abi(rootContent));
                            detail << " rootContent=0x" << std::hex << contentAbi << std::dec;
                        }
                    } else {
                        detail << " XamlRoot=<null>";
                    }
                } catch (...) {
                    detail << " XamlRoot=<exception>";
                }

                try {
                    auto peer = winrt::Windows::UI::Xaml::Automation::Peers::FrameworkElementAutomationPeer::CreatePeerForElement(uiElement);
                    if (peer) {
                        const auto screenRect = peer.GetBoundingRectangle();
                        detail << " UiaScreenRect=(" << std::fixed << std::setprecision(1)
                               << screenRect.X << "," << screenRect.Y << ","
                               << screenRect.Width << "x" << screenRect.Height << ")";
                    } else {
                        detail << " UiaScreenRect=<no-peer>";
                    }
                } catch (const winrt::hresult_error& ex) {
                    detail << " UiaScreenRect=<hr=" << TapLogger::FormatHResult(ex.code()) << ">";
                } catch (...) {
                    detail << " UiaScreenRect=<exception>";
                }

                innerLog.Info(detail.str());

                if (typeName == "Taskbar.TaskbarFrame") {
                    try {
                        winrt::com_ptr<IVisualTreeService3> vts3;
                        {
                            std::lock_guard<std::mutex> lock(mutex_);
                            vts3 = visualTreeService_;
                        }
                        if (vts3) {
                            unsigned int srcCount = 0;
                            PropertyChainSource* sources = nullptr;
                            unsigned int propCount = 0;
                            PropertyChainValue* props = nullptr;
                            const HRESULT hrProps = vts3->GetPropertyValuesChain(
                                handle, &srcCount, &sources, &propCount, &props
                            );
                            if (SUCCEEDED(hrProps) && props != nullptr) {
                                std::ostringstream propLog;
                                propLog << "  [TaskbarFrame Props] handle=0x" << std::hex << handle
                                        << std::dec << " totalProps=" << propCount;
                                int shown = 0;
                                for (unsigned int i = 0; i < propCount; ++i) {
                                    const std::string pName = SafeBstrToUtf8(props[i].PropertyName);
                                    const std::string pVal = SafeBstrToUtf8(props[i].Value);
                                    const std::string pLower = ToLowerAscii(pName);
                                    const bool interestingProp =
                                        pLower.find("monitor") != std::string::npos ||
                                        pLower.find("screen") != std::string::npos ||
                                        pLower.find("primary") != std::string::npos ||
                                        pLower.find("hwnd") != std::string::npos ||
                                        pLower.find("window") != std::string::npos ||
                                        pLower.find("display") != std::string::npos ||
                                        pLower.find("rect") != std::string::npos ||
                                        pLower.find("bound") != std::string::npos ||
                                        pLower.find("position") != std::string::npos ||
                                        pLower.find("alignment") != std::string::npos ||
                                        pLower.find("tag") != std::string::npos ||
                                        pLower.find("name") != std::string::npos ||
                                        pLower.find("automation") != std::string::npos ||
                                        pLower.find("taskbar") != std::string::npos ||
                                        pLower.find("secondary") != std::string::npos;
                                    if (interestingProp && shown < 40) {
                                        propLog << "\n    - " << pName << " = \"" << pVal << "\"";
                                        ++shown;
                                    }
                                    if (props[i].PropertyName) ::SysFreeString(props[i].PropertyName);
                                    if (props[i].Value) ::SysFreeString(props[i].Value);
                                    if (props[i].Type) ::SysFreeString(props[i].Type);
                                    if (props[i].DeclaringType) ::SysFreeString(props[i].DeclaringType);
                                    if (props[i].ValueType) ::SysFreeString(props[i].ValueType);
                                    if (props[i].ItemType) ::SysFreeString(props[i].ItemType);
                                }
                                if (sources != nullptr) {
                                    for (unsigned int i = 0; i < srcCount; ++i) {
                                        if (sources[i].Name) ::SysFreeString(sources[i].Name);
                                        if (sources[i].TargetType) ::SysFreeString(sources[i].TargetType);
                                    }
                                    ::CoTaskMemFree(sources);
                                }
                                ::CoTaskMemFree(props);
                                innerLog.Info(propLog.str());
                            }
                        }

                        if (auto xamlRoot = uiElement.XamlRoot()) {
                            Microsoft::WRL::ComPtr<IUnknown> xrUnk;
                            void* rawXr = nullptr;
                            winrt::copy_to_abi(xamlRoot, rawXr);
                            xrUnk.Attach(static_cast<IUnknown*>(rawXr));
                            Microsoft::WRL::ComPtr<IDesktopWindowXamlSourceNative> xrNative;
                            if (SUCCEEDED(xrUnk.As(&xrNative)) && xrNative) {
                                HWND h = nullptr;
                                const HRESULT hrH = xrNative->get_WindowHandle(&h);
                                std::ostringstream oss;
                                oss << "  [XamlRoot->DWXS-NATIVE] hr=" << TapLogger::FormatHResult(hrH)
                                    << " hwnd=0x" << std::hex << reinterpret_cast<std::uintptr_t>(h);
                                innerLog.Info(oss.str());
                            }
                        }

                        if (auto fe = uiElement.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                            if (auto dc = fe.DataContext()) {
                                Microsoft::WRL::ComPtr<::IInspectable> dcInsp;
                                void* rawDc = nullptr;
                                winrt::copy_to_abi(dc, rawDc);
                                dcInsp.Attach(static_cast<::IInspectable*>(rawDc));
                                innerLog.Info(
                                    "  [TaskbarFrame DataContext] handle=0x" +
                                    ([&]() { std::ostringstream s; s << std::hex << handle; return s.str(); })() +
                                    " class=" + GetInspectableClassName(dcInsp.Get())
                                );
                            }
                        }

                        std::ostringstream chain;
                        chain << "  [TaskbarFrame AncestorChain] handle=0x" << std::hex << handle;
                        winrt::Windows::UI::Xaml::DependencyObject cur = uiElement;
                        for (int depth = 0; depth < 12; ++depth) {
                            auto parent = winrt::Windows::UI::Xaml::Media::VisualTreeHelper::GetParent(cur);
                            if (!parent) {
                                break;
                            }
                            Microsoft::WRL::ComPtr<::IInspectable> pInsp;
                            void* rawP = nullptr;
                            winrt::copy_to_abi(parent, rawP);
                            pInsp.Attach(static_cast<::IInspectable*>(rawP));
                            chain << "\n    [" << std::dec << (depth + 1) << "] abi=0x"
                                  << std::hex << reinterpret_cast<std::uintptr_t>(winrt::get_abi(parent))
                                  << " class=" << GetInspectableClassName(pInsp.Get());
                            if (auto pFe = parent.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                                chain << " name=\"" << TapLogger::WideToUtf8(std::wstring_view(pFe.Name()))
                                      << "\" size=" << std::dec << pFe.ActualWidth() << "x" << pFe.ActualHeight();
                            }
                            cur = parent;
                        }
                        innerLog.Info(chain.str());
                    } catch (...) {
                        innerLog.Warn("  [TaskbarFrame AncestorChain] exception.");
                    }
                }

                if (typeName == "Taskbar.TaskbarBackground" && elemName == "BackgroundControl") {
                    try {
                        const int childCount = winrt::Windows::UI::Xaml::Media::VisualTreeHelper::GetChildrenCount(uiElement);
                        std::ostringstream kids;
                        kids << "  [BackgroundControl Children] handle=0x" << std::hex << handle
                             << std::dec << " count=" << childCount;
                        for (int i = 0; i < childCount; ++i) {
                            auto child = winrt::Windows::UI::Xaml::Media::VisualTreeHelper::GetChild(uiElement, i);
                            if (!child) {
                                continue;
                            }
                            Microsoft::WRL::ComPtr<::IInspectable> cInsp;
                            void* rawC = nullptr;
                            winrt::copy_to_abi(child, rawC);
                            cInsp.Attach(static_cast<::IInspectable*>(rawC));
                            kids << "\n    [" << i << "] class=" << GetInspectableClassName(cInsp.Get());
                            if (auto cFe = child.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                                kids << " name=\"" << TapLogger::WideToUtf8(std::wstring_view(cFe.Name()))
                                     << "\" size=" << cFe.ActualWidth() << "x" << cFe.ActualHeight()
                                     << " vis=" << static_cast<int>(cFe.Visibility())
                                     << " op=" << cFe.Opacity();
                            }
                        }
                        innerLog.Info(kids.str());
                    } catch (...) {
                        innerLog.Warn("  [BackgroundControl Children] exception.");
                    }
                }

                if (typeName == "SystemTray.SystemTrayFrame") {
                    try {
                        const int childCount = winrt::Windows::UI::Xaml::Media::VisualTreeHelper::GetChildrenCount(uiElement);
                        std::ostringstream tray;
                        tray << "  [SystemTrayFrame Info] handle=0x" << std::hex << handle
                             << std::dec << " directChildren=" << childCount;
                        innerLog.Info(tray.str());
                    } catch (...) {
                    }
                }

                if (!compositorProbed_.exchange(true)) {
                    auto visual = winrt::Windows::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(uiElement);
                    auto compositor = visual.Compositor();

                    Microsoft::WRL::ComPtr<::IInspectable> compInsp;
                    void* rawComp = nullptr;
                    winrt::copy_to_abi(compositor, rawComp);
                    compInsp.Attach(static_cast<::IInspectable*>(rawComp));
                    const std::string compClass = GetInspectableClassName(compInsp.Get());

                    Microsoft::WRL::ComPtr<ABI::Windows::UI::Composition::ICompositorInterop> wucInterop;
                    const HRESULT hrWuc = compInsp.As(&wucInterop);

                    Microsoft::WRL::ComPtr<IUnknown> mucInterop;
                    const HRESULT hrMuc = compInsp->QueryInterface(
                        kMicrosoftCompositorInteropIid,
                        reinterpret_cast<void**>(mucInterop.GetAddressOf())
                    );

                    std::lock_guard<std::mutex> lock(mutex_);
                    if (SUCCEEDED(hrWuc)) {
                        detectedCompositor_ = "Windows.UI.Composition (ICompositorInterop OK, class=" + compClass + ")";
                    } else if (SUCCEEDED(hrMuc)) {
                        detectedCompositor_ = "Microsoft.UI.Composition (ICompositorInterop OK, class=" + compClass + ")";
                    } else {
                        detectedCompositor_ = "Unknown Compositor (class=" + compClass + ")";
                    }
                }
            } catch (...) {
                TapLogger::Instance().Warn("UI-thread probe exception.");
            }
        };

        if (dispatcher && !dispatcher.HasThreadAccess()) {
            dispatcher.RunAsync(
                winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                winrt::Windows::UI::Core::DispatchedHandler(inspectBody)
            );
        } else {
            inspectBody();
        }
    } catch (...) {
        TapLogger::Instance().Warn("ProbeInspectableOnUiThread exception.");
    }
}

HRESULT STDMETHODCALLTYPE VisualTreeTap::OnElementStateChanged(
    InstanceHandle /*element*/,
    VisualElementState /*elementState*/,
    LPCWSTR /*context*/
) noexcept {
    return S_OK;
}

void VisualTreeTap::FinalizeProbeAndUnadvise(const char* reason) noexcept {
    if (!advised_.exchange(false)) {
        return;
    }

    try {
        auto& log = TapLogger::Instance();
        winrt::com_ptr<IVisualTreeService3> vts3;
        std::string compositorSummary;
        std::vector<std::string> candidatesCopy;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            vts3 = std::move(visualTreeService_);
            xamlDiagnostics_ = nullptr;
            site_ = nullptr;
            compositorSummary = detectedCompositor_;
            candidatesCopy = candidateNodes_;
        }

        if (vts3) {
            const HRESULT hrUnadvise = vts3->UnadviseVisualTreeChange(this);
            log.Info(
                std::string("IVisualTreeService3::UnadviseVisualTreeChange (reason=") + reason +
                ") -> " + TapLogger::FormatHResult(hrUnadvise)
            );
        }

        std::ostringstream summary;
        summary << "=== STEP 0A PROBE SUMMARY (reason=" << reason << ") ===\n"
                << "  Total Added Nodes   : " << addedCount_.load() << "\n"
                << "  Total Removed Nodes : " << removedCount_.load() << "\n"
                << "  Detected Compositor : " << compositorSummary << "\n"
                << "  Candidate Nodes (" << candidatesCopy.size() << "):";
        for (const auto& c : candidatesCopy) {
            summary << "\n    - " << c;
        }
        summary << "\n=== PROBE COMPLETE (NO TASKBAR MODIFICATIONS PERFORMED) ===";
        log.Info(summary.str());
    } catch (...) {
        TapLogger::Instance().Error("FinalizeProbeAndUnadvise caught unknown exception.");
    }
}

} // namespace tintide::tap
