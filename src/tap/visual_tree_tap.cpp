#include "tap/visual_tree_tap.hpp"

#include "core/tap_contract.hpp"
#include "tap/tap_logger.hpp"

#include <windows.ui.composition.interop.h>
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
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <iomanip>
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
        } else {
            mode_ = Mode::ReadOnlyProbe;
            log.Info("TAP mode = ReadOnlyProbe.");
        }

        stopRequested_.store(false);
        shutdownRequested_.store(false);

        if (mode_ == Mode::PersistentServe) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                parentMap_.clear();
                backgroundControlHandle_ = 0;
                backgroundFillHandle_ = 0;
                backgroundStrokeHandle_ = 0;
            }

            // 1. One-shot zero-reentrancy handle scan on the SetSite thread.
            const HRESULT hrAdvise = vts3->AdviseVisualTreeChange(this);
            log.Info("IVisualTreeService3::AdviseVisualTreeChange (zero-reentrancy scan) -> " + TapLogger::FormatHResult(hrAdvise));
            if (FAILED(hrAdvise)) {
                return hrAdvise;
            }

            // 2. Resolve the 3 captured handles AFTER AdviseVisualTreeChange returns (outside callback).
            const bool resolvedOk = ResolveCapturedTargetsAfterScan(diag.get());

            // 3. Immediately Unadvise on the EXACT SAME thread and do NOT retain site_/vts3/diag,
            //    eliminating any COM refcount cycle or cross-thread Unadvise crash in Windows.UI.Xaml.dll.
            const HRESULT hrUnadvise = vts3->UnadviseVisualTreeChange(this);
            log.Info("IVisualTreeService3::UnadviseVisualTreeChange (same-thread immediate) -> " + TapLogger::FormatHResult(hrUnadvise));

            {
                std::lock_guard<std::mutex> lock(mutex_);
                parentMap_.clear();
            }

            if (!resolvedOk) {
                log.Warn("Taskbar BackgroundControl not ready during initial scan; exiting cleanly for host retry.");
                return S_OK;
            }

            // 4. Launch persistent dormant Named Pipe server inside explorer.exe so Tintide.exe can
            //    reconnect indefinitely without ever calling InitializeXamlDiagnosticsEx again.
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

bool VisualTreeTap::IsDescendantOf(InstanceHandle node, InstanceHandle ancestor) const {
    if (node == 0 || ancestor == 0) {
        return false;
    }
    InstanceHandle cur = node;
    for (int depth = 0; depth < 16 && cur != 0; ++depth) {
        if (cur == ancestor) {
            return true;
        }
        const auto it = parentMap_.find(cur);
        if (it == parentMap_.end()) {
            return false;
        }
        cur = it->second;
    }
    return false;
}

HRESULT STDMETHODCALLTYPE VisualTreeTap::OnVisualTreeChange(
    ParentChildRelation relation,
    VisualElement element,
    VisualMutationType mutationType
) noexcept {
    try {
        if (mode_ == Mode::PersistentServe) {
            // HARD SAFETY: Pure C++ handle bookkeeping ONLY — ZERO COM/WinRT calls inside callback.
            if (mutationType == VisualMutationType::Remove) {
                return S_OK;
            }
            const std::string typeName = SafeBstrToUtf8(element.Type);
            const std::string elemName = SafeBstrToUtf8(element.Name);

            std::lock_guard<std::mutex> lock(mutex_);
            parentMap_[element.Handle] = relation.Parent;

            if (typeName == "Taskbar.TaskbarBackground" && elemName == "BackgroundControl" &&
                backgroundControlHandle_ == 0) {
                backgroundControlHandle_ = element.Handle;
            } else if (elemName == "BackgroundFill" && backgroundControlHandle_ != 0 &&
                       backgroundFillHandle_ == 0 &&
                       IsDescendantOf(element.Handle, backgroundControlHandle_)) {
                backgroundFillHandle_ = element.Handle;
            } else if (elemName == "BackgroundStroke" && backgroundControlHandle_ != 0 &&
                       backgroundStrokeHandle_ == 0 &&
                       IsDescendantOf(element.Handle, backgroundControlHandle_)) {
                backgroundStrokeHandle_ = element.Handle;
            } else if (typeName == "SystemTray.SystemTrayFrame" && systemTrayFrameHandle_ == 0) {
                systemTrayFrameHandle_ = element.Handle;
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

        const bool shouldInspect =
            (!compositorProbed_.load() && (interesting || seq <= 12)) ||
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

bool VisualTreeTap::ResolveCapturedTargetsAfterScan(IXamlDiagnostics* diag) noexcept {
    try {
        InstanceHandle bgHandle = 0;
        InstanceHandle fillHandle = 0;
        InstanceHandle strokeHandle = 0;
        InstanceHandle trayHandle = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            bgHandle = backgroundControlHandle_;
            fillHandle = backgroundFillHandle_;
            strokeHandle = backgroundStrokeHandle_;
            trayHandle = systemTrayFrameHandle_;
        }

        std::ostringstream scanMsg;
        scanMsg << "Scan handles: BackgroundControl=0x" << std::hex << bgHandle
                << " BackgroundFill=0x" << fillHandle
                << " BackgroundStroke=0x" << strokeHandle
                << " SystemTrayFrame=0x" << trayHandle;
        TapLogger::Instance().Info(scanMsg.str());

        if (bgHandle == 0) {
            return false;
        }

        auto bgControl = TryResolveUiElement(diag, bgHandle, "BackgroundControl");
        if (!bgControl) {
            return false;
        }
        auto bgFill = TryResolveUiElement(diag, fillHandle, "BackgroundFill");
        auto bgStroke = TryResolveUiElement(diag, strokeHandle, "BackgroundStroke");
        auto trayFrame = (trayHandle != 0) ? TryResolveUiElement(diag, trayHandle, "SystemTrayFrame") : nullptr;

        auto dispatcher = bgControl.Dispatcher();
        if (!dispatcher) {
            TapLogger::Instance().Error("BackgroundControl.Dispatcher() returned null.");
            return false;
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            backgroundControl_ = bgControl;
            backgroundFill_ = bgFill;
            backgroundStroke_ = bgStroke;
            systemTrayFrame_ = trayFrame;
            taskbarDispatcher_ = dispatcher;
        }

        TapLogger::Instance().Info("Resolved taskbar XAML targets & CoreDispatcher cleanly outside callback.");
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
            4096,
            4096,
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

        log.Info("Persistent dormant TAP pipe server listening on " + TapLogger::WideToUtf8(pipeName));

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

            log.Info("Tintide host connected to persistent TAP pipe server.");
            std::uint64_t currentSessionGen = 0;

            while (!selfKeepAlive->shutdownRequested_.load()) {
                TapMessage msg{};
                if (!ReadExactBytes(pipe.Get(), &msg, static_cast<DWORD>(sizeof(msg)))) {
                    if (currentSessionGen != 0) {
                        LARGE_INTEGER qpc{};
                        ::QueryPerformanceCounter(&qpc);
                        log.Warn("Host pipe disconnected unexpectedly; triggering immediate taskbar recovery.");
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
                    if (currentSessionGen != 0) {
                        selfKeepAlive->watchdog_.Stop();
                    }
                    const std::uint64_t gen = selfKeepAlive->nextSessionGen_.fetch_add(1) + 1;
                    selfKeepAlive->activeSessionGen_.store(gen);
                    currentSessionGen = gen;

                    HANDLE surfHandle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(msg.surfaceHandleValue));
                    HANDLE procHandle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(msg.hostProcessHandleValue));

                    std::ostringstream oss;
                    oss << "Received MountSurface (gen=" << gen << "): surface=0x" << std::hex << msg.surfaceHandleValue
                        << " hostProc=0x" << msg.hostProcessHandleValue
                        << std::dec << " logical=" << msg.logicalWidth << "x" << msg.logicalHeight
                        << " visible=" << msg.visible;
                    log.Info(oss.str());

                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        selfKeepAlive->pendingSurfaceHandle_.Reset(surfHandle);
                        selfKeepAlive->requestedLogicalWidth_ = msg.logicalWidth;
                        selfKeepAlive->requestedLogicalHeight_ = msg.logicalHeight;
                        selfKeepAlive->desiredVisible_ = (msg.visible != 0);
                    }

                    if (procHandle != nullptr) {
                        winrt::com_ptr<VisualTreeTap> wdKeepAlive = selfKeepAlive;
                        selfKeepAlive->watchdog_.Start(
                            UniqueHandle(procHandle),
                            [wdKeepAlive, gen](std::int64_t triggerQpc) {
                                wdKeepAlive->RestoreSessionAsync(gen, "watchdog-host-exited", triggerQpc, false);
                            }
                        );
                    }

                    selfKeepAlive->DispatchMountOnUiThread(gen);

                    TapReply reply{};
                    reply.magic = kTapMessageMagic;
                    reply.status = TapStatus::Ok;
                    reply.dllHash = selfKeepAlive->dllHash_;
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                } else if (msg.command == TapCommand::SyncSize) {
                    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
                    bool hasTarget = false;
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        dispatcher = selfKeepAlive->taskbarDispatcher_;
                        hasTarget = static_cast<bool>(selfKeepAlive->backgroundControl_);
                        if (msg.logicalWidth > 0.0f) {
                            selfKeepAlive->requestedLogicalWidth_ = msg.logicalWidth;
                        }
                        if (msg.logicalHeight > 0.0f) {
                            selfKeepAlive->requestedLogicalHeight_ = msg.logicalHeight;
                        }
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
                        log.Warn("SyncSize requested but TAP session/target is not ready; reporting NotReady.");
                    } else {
                        const std::uint64_t gen = currentSessionGen;
                        const float fallbackW = msg.logicalWidth;
                        const float fallbackH = msg.logicalHeight;
                        dispatcher.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, gen, fallbackW, fallbackH]() {
                                selfKeepAlive->SyncSpriteSizeOnUiThread(gen, fallbackW, fallbackH);
                            })
                        );
                        reply.status = TapStatus::Ok;
                    }
                    WriteExactBytes(pipe.Get(), &reply, static_cast<DWORD>(sizeof(reply)));
                } else if (msg.command == TapCommand::SetVisible) {
                    const bool visible = (msg.visible != 0);
                    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        selfKeepAlive->desiredVisible_ = visible;
                        dispatcher = selfKeepAlive->taskbarDispatcher_;
                    }
                    if (dispatcher) {
                        dispatcher.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, visible]() {
                                selfKeepAlive->SetVisualVisibleOnUiThread(visible);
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
                    winrt::Windows::UI::Core::CoreDispatcher dispatcher{nullptr};
                    {
                        std::lock_guard<std::mutex> lock(selfKeepAlive->mutex_);
                        selfKeepAlive->desiredTrayShadow_ = enabled;
                        selfKeepAlive->desiredTrayShadowLightTheme_ = lightTheme;
                        dispatcher = selfKeepAlive->taskbarDispatcher_;
                    }
                    if (dispatcher) {
                        dispatcher.RunAsync(
                            winrt::Windows::UI::Core::CoreDispatcherPriority::Normal,
                            winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, enabled, lightTheme]() {
                                selfKeepAlive->SetTrayShadowOnUiThread(enabled, lightTheme);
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
                    log.Info("Received graceful Detach; restoring native taskbar and returning to dormant sleep.");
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
                    log.Info("Received ShutdownTap (DLL upgrade); restoring taskbar and stopping pipe server.");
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

        log.Info("Persistent TAP pipe server stopped cleanly.");
    }).detach();
}

void VisualTreeTap::DispatchMountOnUiThread(std::uint64_t sessionGen) noexcept {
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
        winrt::Windows::UI::Core::DispatchedHandler([selfKeepAlive, sessionGen]() {
            selfKeepAlive->MountSurfaceOnUiThread(sessionGen);
        })
    );
}

void VisualTreeTap::MountSurfaceOnUiThread(std::uint64_t sessionGen) noexcept {
    try {
        if (activeSessionGen_.load() != sessionGen || shutdownRequested_.load()) {
            return;
        }

        auto& log = TapLogger::Instance();
        winrt::Windows::UI::Xaml::UIElement bgControl{nullptr};
        winrt::Windows::UI::Xaml::UIElement bgFill{nullptr};
        winrt::Windows::UI::Xaml::UIElement bgStroke{nullptr};
        UniqueHandle consumedSurface;
        float fallbackW = 0.0f;
        float fallbackH = 0.0f;
        bool visible = true;
        bool shadowEnabled = false;
        bool shadowLightTheme = false;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            bgControl = backgroundControl_;
            bgFill = backgroundFill_;
            bgStroke = backgroundStroke_;
            consumedSurface = std::move(pendingSurfaceHandle_);
            fallbackW = requestedLogicalWidth_;
            fallbackH = requestedLogicalHeight_;
            visible = desiredVisible_;
            shadowEnabled = desiredTrayShadow_;
            shadowLightTheme = desiredTrayShadowLightTheme_;
        }

        if (!bgControl || !consumedSurface) {
            log.Warn("MountSurfaceOnUiThread: missing BackgroundControl or surface handle.");
            return;
        }

        // Save original Fill/Stroke state once before hiding.
        if (bgFill && !savedFillState_) {
            originalFillVisibility_ = bgFill.Visibility();
            originalFillOpacity_ = bgFill.Opacity();
            savedFillState_ = true;
            bgFill.Opacity(0.0);
            bgFill.Visibility(winrt::Windows::UI::Xaml::Visibility::Collapsed);
            log.Info("Hid native BackgroundFill.");
        }
        if (bgStroke && !savedStrokeState_) {
            originalStrokeVisibility_ = bgStroke.Visibility();
            originalStrokeOpacity_ = bgStroke.Opacity();
            savedStrokeState_ = true;
            bgStroke.Opacity(0.0);
            bgStroke.Visibility(winrt::Windows::UI::Xaml::Visibility::Collapsed);
            log.Info("Hid native BackgroundStroke (1px top line).");
        }

        auto hostVisual = winrt::Windows::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(bgControl);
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
        const HRESULT hrSurf = interop->CreateCompositionSurfaceForHandle(consumedSurface.Get(), abiSurface.GetAddressOf());
        if (FAILED(hrSurf) || !abiSurface) {
            log.Error("CreateCompositionSurfaceForHandle failed -> " + TapLogger::FormatHResult(hrSurf));
            return;
        }

        winrt::Windows::UI::Composition::ICompositionSurface surface{nullptr};
        winrt::copy_from_abi(surface, abiSurface.Get());

        auto brush = compositor.CreateSurfaceBrush(surface);
        brush.Stretch(winrt::Windows::UI::Composition::CompositionStretch::Fill);

        float targetW = fallbackW;
        float targetH = fallbackH;
        auto fe = bgControl.try_as<winrt::Windows::UI::Xaml::FrameworkElement>();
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
        sprite.IsVisible(visible);

        if (fe) {
            if (hasSizeChangedToken_) {
                fe.SizeChanged(sizeChangedToken_);
                hasSizeChangedToken_ = false;
            }
            winrt::com_ptr<VisualTreeTap> selfKeepAlive;
            selfKeepAlive.copy_from(this);
            sizeChangedToken_ = fe.SizeChanged(
                [selfKeepAlive](
                    const winrt::Windows::Foundation::IInspectable&,
                    const winrt::Windows::UI::Xaml::SizeChangedEventArgs& args
                ) {
                    if (selfKeepAlive->mountedSprite_) {
                        const auto sz = args.NewSize();
                        if (sz.Width > 0.0f && sz.Height > 0.0f) {
                            const auto prev = selfKeepAlive->mountedSprite_.Size();
                            if (std::fabs(prev.x - sz.Width) > 0.25f || std::fabs(prev.y - sz.Height) > 0.25f) {
                                selfKeepAlive->mountedSprite_.Size(
                                    winrt::Windows::Foundation::Numerics::float2{sz.Width, sz.Height}
                                );
                                std::ostringstream oss;
                                oss << "FrameworkElement.SizeChanged synced SpriteVisual: "
                                    << prev.x << "x" << prev.y << " -> " << sz.Width << "x" << sz.Height;
                                TapLogger::Instance().Info(oss.str());
                            }
                        }
                    }
                }
            );
            hasSizeChangedToken_ = true;
        }

        auto rootContainer = compositor.CreateContainerVisual();
        rootContainer.Children().InsertAtBottom(sprite);

        auto shadowContainer = compositor.CreateContainerVisual();
        shadowContainer.IsVisible(visible && shadowEnabled);
        rootContainer.Children().InsertAtTop(shadowContainer);

        winrt::Windows::UI::Xaml::Hosting::ElementCompositionPreview::SetElementChildVisual(bgControl, rootContainer);

        mountedSurface_ = surface;
        mountedBrush_ = brush;
        mountedSprite_ = sprite;
        rootContainer_ = rootContainer;
        trayShadowContainer_ = shadowContainer;
        isMounted_ = true;
        trayShadowEnabled_ = shadowEnabled;
        trayShadowLightTheme_ = shadowLightTheme;
        lastTrayShadowSignature_ = 0;

        if (systemTrayFrame_) {
            if (auto trayFe = systemTrayFrame_.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                if (hasTrayLayoutUpdatedToken_) {
                    trayFe.LayoutUpdated(trayLayoutUpdatedToken_);
                    hasTrayLayoutUpdatedToken_ = false;
                }
                winrt::com_ptr<VisualTreeTap> selfKeepAlive;
                selfKeepAlive.copy_from(this);
                trayLayoutUpdatedToken_ = trayFe.LayoutUpdated(
                    [selfKeepAlive](
                        const winrt::Windows::Foundation::IInspectable&,
                        const winrt::Windows::Foundation::IInspectable&
                    ) {
                        if (selfKeepAlive->isMounted_ && selfKeepAlive->trayShadowEnabled_) {
                            selfKeepAlive->RebuildTrayShadowsOnUiThread(false);
                        }
                    }
                );
                hasTrayLayoutUpdatedToken_ = true;
            }
        }

        if (trayShadowEnabled_) {
            RebuildTrayShadowsOnUiThread(true);
        }

        const auto hvSize = hostVisual.Size();
        std::ostringstream oss;
        oss << "Mounted cross-process SpriteVisual (gen=" << sessionGen
            << ", visible=" << (visible ? "true" : "false")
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

void VisualTreeTap::SyncSpriteSizeOnUiThread(
    std::uint64_t sessionGen,
    float fallbackW,
    float fallbackH
) noexcept {
    try {
        if (activeSessionGen_.load() != sessionGen || shutdownRequested_.load()) {
            return;
        }
        if (!mountedSprite_ || !backgroundControl_) {
            TapLogger::Instance().Warn("SyncSpriteSizeOnUiThread: mountedSprite_ or backgroundControl_ is null.");
            return;
        }

        float targetW = fallbackW;
        float targetH = fallbackH;
        if (auto fe = backgroundControl_.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
            if (fe.ActualWidth() > 0.0) {
                targetW = static_cast<float>(fe.ActualWidth());
            }
            if (fe.ActualHeight() > 0.0) {
                targetH = static_cast<float>(fe.ActualHeight());
            }
        }
        targetW = std::max(1.0f, targetW);
        targetH = std::max(1.0f, targetH);

        const auto prev = mountedSprite_.Size();
        if (std::fabs(prev.x - targetW) > 0.25f || std::fabs(prev.y - targetH) > 0.25f) {
            mountedSprite_.Size(winrt::Windows::Foundation::Numerics::float2{targetW, targetH});
            std::ostringstream oss;
            oss << "SyncSize updated SpriteVisual: " << prev.x << "x" << prev.y
                << " -> " << targetW << "x" << targetH
                << " (hostHint=" << fallbackW << "x" << fallbackH << ")";
            TapLogger::Instance().Info(oss.str());
        }
        if (trayShadowEnabled_) {
            RebuildTrayShadowsOnUiThread(false);
        }
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("SyncSpriteSizeOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("SyncSpriteSizeOnUiThread unknown exception.");
    }
}

void VisualTreeTap::SetVisualVisibleOnUiThread(bool visible) noexcept {
    try {
        if (mountedSprite_) {
            mountedSprite_.IsVisible(visible);
        }
        if (trayShadowContainer_) {
            trayShadowContainer_.IsVisible(visible && trayShadowEnabled_);
        }
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("SetVisualVisibleOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("SetVisualVisibleOnUiThread unknown exception.");
    }
}

void VisualTreeTap::ClearTrayShadowsOnUiThread() noexcept {
    try {
        if (trayShadowContainer_) {
            trayShadowContainer_.Children().RemoveAll();
            trayShadowContainer_.IsVisible(false);
        }
        lastTrayShadowSignature_ = 0;
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("ClearTrayShadowsOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("ClearTrayShadowsOnUiThread unknown exception.");
    }
}

void VisualTreeTap::SetTrayShadowOnUiThread(bool enabled, bool lightTheme) noexcept {
    try {
        const bool changed = (trayShadowEnabled_ != enabled) || (trayShadowLightTheme_ != lightTheme);
        trayShadowEnabled_ = enabled;
        trayShadowLightTheme_ = lightTheme;
        if (!isMounted_ || !trayShadowContainer_) {
            return;
        }
        if (!enabled) {
            ClearTrayShadowsOnUiThread();
            if (changed) {
                TapLogger::Instance().Info("Tray shadows disabled and cleared.");
            }
            return;
        }
        RebuildTrayShadowsOnUiThread(changed);
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("SetTrayShadowOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("SetTrayShadowOnUiThread unknown exception.");
    }
}

void VisualTreeTap::RebuildTrayShadowsOnUiThread(bool forceRebuild) noexcept {
    try {
        if (!isMounted_ || !trayShadowEnabled_ || !trayShadowContainer_ || !backgroundControl_ || !systemTrayFrame_) {
            return;
        }

        struct ShadowTarget {
            winrt::Windows::UI::Xaml::Controls::TextBlock textBlock{nullptr};
            winrt::Windows::UI::Xaml::Controls::Image image{nullptr};
            float x = 0.0f;
            float y = 0.0f;
            float w = 0.0f;
            float h = 0.0f;
        };

        std::vector<ShadowTarget> targets;
        targets.reserve(24);

        struct WalkNode {
            winrt::Windows::UI::Xaml::DependencyObject obj{nullptr};
            int depth = 0;
        };
        std::vector<WalkNode> stack;
        stack.reserve(64);
        stack.push_back(WalkNode{systemTrayFrame_, 0});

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
                // AdaptiveTextBlock stacks Underlay / Base / AccentOverlay; shadow only Base to avoid triple-stacking.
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
                        const auto xform = uie.TransformToVisual(backgroundControl_);
                        const auto pt = xform.TransformPoint(winrt::Windows::Foundation::Point{0.0f, 0.0f});
                        if (pt.X >= -16.0f && pt.Y >= -16.0f && pt.X < 16384.0f && pt.Y < 512.0f) {
                            ShadowTarget st{};
                            st.textBlock = tb;
                            st.image = img;
                            st.x = pt.X;
                            st.y = pt.Y;
                            st.w = w;
                            st.h = h;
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

        // Compute fast layout signature so unchanged LayoutUpdated passes do zero Composition allocations.
        std::uint64_t sig = 14695981039346656037ull;
        auto mix = [&](std::uint64_t v) {
            sig ^= v;
            sig *= 1099511628211ull;
        };
        mix(trayShadowLightTheme_ ? 1ull : 0ull);
        mix(static_cast<std::uint64_t>(targets.size()));
        for (const auto& t : targets) {
            mix(static_cast<std::uint64_t>(t.textBlock ? 1 : 2));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.x * 2.0f))));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.y * 2.0f))));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.w * 2.0f))));
            mix(static_cast<std::uint64_t>(static_cast<std::int32_t>(std::lround(t.h * 2.0f))));
        }

        if (!forceRebuild && sig == lastTrayShadowSignature_) {
            return;
        }

        trayShadowContainer_.Children().RemoveAll();
        auto compositor = trayShadowContainer_.Compositor();

        const winrt::Windows::UI::Color shadowColor = trayShadowLightTheme_
            ? winrt::Windows::UI::ColorHelper::FromArgb(255, 255, 255, 255)
            : winrt::Windows::UI::ColorHelper::FromArgb(255, 10, 14, 22);
        const float blurRadius = trayShadowLightTheme_ ? 6.0f : 5.5f;
        const float opacity = trayShadowLightTheme_ ? 0.78f : 0.62f;
        const winrt::Windows::Foundation::Numerics::float3 offset = trayShadowLightTheme_
            ? winrt::Windows::Foundation::Numerics::float3{0.0f, 0.0f, 0.0f}
            : winrt::Windows::Foundation::Numerics::float3{0.0f, 0.6f, 0.0f};

        std::size_t tbCount = 0;
        std::size_t imgCount = 0;
        for (const auto& t : targets) {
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
            sv.Shadow(shadow);
            trayShadowContainer_.Children().InsertAtTop(sv);

            if (t.textBlock) {
                ++tbCount;
            } else {
                ++imgCount;
            }
        }

        bool hostVisible = true;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            hostVisible = desiredVisible_;
        }
        trayShadowContainer_.IsVisible(hostVisible && trayShadowEnabled_);
        lastTrayShadowSignature_ = sig;

        std::ostringstream oss;
        oss << "Tray shadows rebuilt (total=" << (tbCount + imgCount)
            << ", textBlocks=" << tbCount
            << ", images=" << imgCount
            << ", lightTheme=" << (trayShadowLightTheme_ ? 1 : 0) << ")";
        TapLogger::Instance().Info(oss.str());
    } catch (const winrt::hresult_error& ex) {
        TapLogger::Instance().Warn("RebuildTrayShadowsOnUiThread exception: " + TapLogger::FormatHResult(ex.code()));
    } catch (...) {
        TapLogger::Instance().Warn("RebuildTrayShadowsOnUiThread unknown exception.");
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
        pendingSurfaceHandle_.Reset();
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

        if (systemTrayFrame_ && hasTrayLayoutUpdatedToken_) {
            if (auto trayFe = systemTrayFrame_.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                trayFe.LayoutUpdated(trayLayoutUpdatedToken_);
            }
            hasTrayLayoutUpdatedToken_ = false;
        }
        ClearTrayShadowsOnUiThread();

        if (backgroundControl_) {
            if (hasSizeChangedToken_) {
                if (auto fe = backgroundControl_.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                    fe.SizeChanged(sizeChangedToken_);
                }
                hasSizeChangedToken_ = false;
            }
            winrt::Windows::UI::Xaml::Hosting::ElementCompositionPreview::SetElementChildVisual(backgroundControl_, nullptr);
        }
        trayShadowContainer_ = nullptr;
        rootContainer_ = nullptr;
        mountedSprite_ = nullptr;
        mountedBrush_ = nullptr;
        mountedSurface_ = nullptr;
        isMounted_ = false;
        trayShadowEnabled_ = false;
        lastTrayShadowSignature_ = 0;

        if (backgroundFill_ && savedFillState_) {
            backgroundFill_.Opacity(originalFillOpacity_);
            backgroundFill_.Visibility(originalFillVisibility_);
            savedFillState_ = false;
        }
        if (backgroundStroke_ && savedStrokeState_) {
            backgroundStroke_.Opacity(originalStrokeOpacity_);
            backgroundStroke_.Visibility(originalStrokeVisibility_);
            savedStrokeState_ = false;
        }

        if (releaseTargets) {
            std::lock_guard<std::mutex> lock(mutex_);
            backgroundControl_ = nullptr;
            backgroundFill_ = nullptr;
            backgroundStroke_ = nullptr;
            systemTrayFrame_ = nullptr;
            taskbarDispatcher_ = nullptr;
        }

        const double elapsedMs = ElapsedMsSinceQpc(triggerQpc);
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2)
            << "Native taskbar restored cleanly (reason=" << reason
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

void VisualTreeTap::ProbeDispatcherAndApp() noexcept {
    try {
        auto& log = TapLogger::Instance();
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
    const std::string& /*typeName*/,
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
        auto inspectBody = [this, uiElement, elemName, runtimeClass]() {
            try {
                auto& innerLog = TapLogger::Instance();
                std::ostringstream detail;
                detail << "[UI-THREAD PROBE] name=\"" << elemName << "\" class=\"" << runtimeClass << "\"";
                if (auto fe = uiElement.try_as<winrt::Windows::UI::Xaml::FrameworkElement>()) {
                    detail << " ActualSize=" << fe.ActualWidth() << "x" << fe.ActualHeight()
                           << " Opacity=" << fe.Opacity()
                           << " Visibility=" << static_cast<int>(fe.Visibility());
                }
                innerLog.Info(detail.str());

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
