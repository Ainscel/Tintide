#include "core/tap_contract.hpp"
#include "tap/tap_logger.hpp"
#include "tap/visual_tree_tap.hpp"

#include <unknwn.h>
#include <winrt/base.h>

namespace {

HMODULE gModuleHandle = nullptr;

class TintideTapClassFactory : public winrt::implements<TintideTapClassFactory, IClassFactory> {
public:
    HRESULT STDMETHODCALLTYPE CreateInstance(
        IUnknown* pUnkOuter,
        REFIID riid,
        void** ppvObject
    ) noexcept override {
        if (ppvObject == nullptr) {
            return E_POINTER;
        }
        *ppvObject = nullptr;
        if (pUnkOuter != nullptr) {
            return CLASS_E_NOAGGREGATION;
        }
        try {
            auto tap = winrt::make_self<tintide::tap::VisualTreeTap>();
            const HRESULT hr = tap->QueryInterface(riid, ppvObject);
            tintide::tap::TapLogger::Instance().Info(
                "TintideTapClassFactory::CreateInstance -> " + tintide::tap::TapLogger::FormatHResult(hr)
            );
            return hr;
        } catch (...) {
            tintide::tap::TapLogger::Instance().Error("TintideTapClassFactory::CreateInstance exception.");
            return E_FAIL;
        }
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL /*fLock*/) noexcept override {
        return S_OK;
    }
};

} // namespace

// HARD RULE: DllMain performs ZERO COM init, ZERO locks, ZERO blocking waits, ZERO I/O.
BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReasonForCall, LPVOID /*lpReserved*/) {
    if (ulReasonForCall == DLL_PROCESS_ATTACH) {
        gModuleHandle = hModule;
        ::DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (ppv == nullptr) {
        return E_POINTER;
    }
    *ppv = nullptr;

    auto& log = tintide::tap::TapLogger::Instance();
    log.Info("DllGetClassObject invoked inside explorer.exe.");

    if (rclsid != tintide::tap::kTintideTapClsid) {
        log.Warn("DllGetClassObject: requested CLSID did not match kTintideTapClsid.");
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    try {
        auto factory = winrt::make_self<TintideTapClassFactory>();
        const HRESULT hr = factory->QueryInterface(riid, ppv);
        log.Info("DllGetClassObject QueryInterface -> " + tintide::tap::TapLogger::FormatHResult(hr));
        return hr;
    } catch (...) {
        log.Error("DllGetClassObject caught unknown exception.");
        return E_FAIL;
    }
}

STDAPI DllCanUnloadNow() {
    return (winrt::get_module_lock() == 0) ? S_OK : S_FALSE;
}
