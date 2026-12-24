#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>
#include <objbase.h>
#include <oleauto.h>

#include <string_view>
#include <utility>

namespace tintide {

class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE handle) noexcept : handle_(Normalize(handle)) {}
    ~UniqueHandle() noexcept { Reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    void Reset(HANDLE newHandle = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::CloseHandle(handle_);
        }
        handle_ = Normalize(newHandle);
    }

    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] HANDLE* Put() noexcept {
        Reset();
        return &handle_;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    static HANDLE Normalize(HANDLE handle) noexcept {
        return (handle == INVALID_HANDLE_VALUE) ? nullptr : handle;
    }

    HANDLE handle_ = nullptr;
};

class UniqueModule {
public:
    UniqueModule() noexcept = default;
    explicit UniqueModule(HMODULE module) noexcept : module_(module) {}
    ~UniqueModule() noexcept { Reset(); }

    UniqueModule(const UniqueModule&) = delete;
    UniqueModule& operator=(const UniqueModule&) = delete;

    UniqueModule(UniqueModule&& other) noexcept
        : module_(std::exchange(other.module_, nullptr)) {}

    UniqueModule& operator=(UniqueModule&& other) noexcept {
        if (this != &other) {
            Reset();
            module_ = std::exchange(other.module_, nullptr);
        }
        return *this;
    }

    void Reset(HMODULE newModule = nullptr) noexcept {
        if (module_ != nullptr) {
            ::FreeLibrary(module_);
        }
        module_ = newModule;
    }

    [[nodiscard]] HMODULE Get() const noexcept { return module_; }
    [[nodiscard]] explicit operator bool() const noexcept { return module_ != nullptr; }

private:
    HMODULE module_ = nullptr;
};

class UniqueRegKey {
public:
    UniqueRegKey() noexcept = default;
    explicit UniqueRegKey(HKEY key) noexcept : key_(key) {}
    ~UniqueRegKey() noexcept { Reset(); }

    UniqueRegKey(const UniqueRegKey&) = delete;
    UniqueRegKey& operator=(const UniqueRegKey&) = delete;

    UniqueRegKey(UniqueRegKey&& other) noexcept
        : key_(std::exchange(other.key_, nullptr)) {}

    UniqueRegKey& operator=(UniqueRegKey&& other) noexcept {
        if (this != &other) {
            Reset();
            key_ = std::exchange(other.key_, nullptr);
        }
        return *this;
    }

    void Reset(HKEY newKey = nullptr) noexcept {
        if (key_ != nullptr) {
            ::RegCloseKey(key_);
        }
        key_ = newKey;
    }

    [[nodiscard]] HKEY Get() const noexcept { return key_; }
    [[nodiscard]] HKEY* Put() noexcept {
        Reset();
        return &key_;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return key_ != nullptr; }

private:
    HKEY key_ = nullptr;
};

class UniqueWinEventHook {
public:
    UniqueWinEventHook() noexcept = default;
    explicit UniqueWinEventHook(HWINEVENTHOOK hook) noexcept : hook_(hook) {}
    ~UniqueWinEventHook() noexcept { Reset(); }

    UniqueWinEventHook(const UniqueWinEventHook&) = delete;
    UniqueWinEventHook& operator=(const UniqueWinEventHook&) = delete;

    UniqueWinEventHook(UniqueWinEventHook&& other) noexcept
        : hook_(std::exchange(other.hook_, nullptr)) {}

    UniqueWinEventHook& operator=(UniqueWinEventHook&& other) noexcept {
        if (this != &other) {
            Reset();
            hook_ = std::exchange(other.hook_, nullptr);
        }
        return *this;
    }

    void Reset(HWINEVENTHOOK newHook = nullptr) noexcept {
        if (hook_ != nullptr) {
            ::UnhookWinEvent(hook_);
        }
        hook_ = newHook;
    }

    [[nodiscard]] HWINEVENTHOOK Get() const noexcept { return hook_; }
    [[nodiscard]] explicit operator bool() const noexcept { return hook_ != nullptr; }

private:
    HWINEVENTHOOK hook_ = nullptr;
};

class UniqueLocalMem {
public:
    UniqueLocalMem() noexcept = default;
    explicit UniqueLocalMem(HLOCAL mem) noexcept : mem_(mem) {}
    ~UniqueLocalMem() noexcept { Reset(); }

    UniqueLocalMem(const UniqueLocalMem&) = delete;
    UniqueLocalMem& operator=(const UniqueLocalMem&) = delete;

    UniqueLocalMem(UniqueLocalMem&& other) noexcept
        : mem_(std::exchange(other.mem_, nullptr)) {}

    UniqueLocalMem& operator=(UniqueLocalMem&& other) noexcept {
        if (this != &other) {
            Reset();
            mem_ = std::exchange(other.mem_, nullptr);
        }
        return *this;
    }

    void Reset(HLOCAL newMem = nullptr) noexcept {
        if (mem_ != nullptr) {
            ::LocalFree(mem_);
        }
        mem_ = newMem;
    }

    [[nodiscard]] HLOCAL Get() const noexcept { return mem_; }
    [[nodiscard]] explicit operator bool() const noexcept { return mem_ != nullptr; }

private:
    HLOCAL mem_ = nullptr;
};

class UniqueSid {
public:
    UniqueSid() noexcept = default;
    explicit UniqueSid(PSID sid) noexcept : sid_(sid) {}
    ~UniqueSid() noexcept { Reset(); }

    UniqueSid(const UniqueSid&) = delete;
    UniqueSid& operator=(const UniqueSid&) = delete;

    void Reset(PSID newSid = nullptr) noexcept {
        if (sid_ != nullptr) {
            ::LocalFree(sid_);
        }
        sid_ = newSid;
    }

    [[nodiscard]] PSID Get() const noexcept { return sid_; }
    [[nodiscard]] PSID* Put() noexcept {
        Reset();
        return &sid_;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return sid_ != nullptr; }

private:
    PSID sid_ = nullptr;
};

class UniqueBstr {
public:
    UniqueBstr() noexcept = default;
    explicit UniqueBstr(BSTR value) noexcept : value_(value) {}
    ~UniqueBstr() noexcept { Reset(); }

    UniqueBstr(const UniqueBstr&) = delete;
    UniqueBstr& operator=(const UniqueBstr&) = delete;

    void Reset(BSTR newValue = nullptr) noexcept {
        if (value_ != nullptr) {
            ::SysFreeString(value_);
        }
        value_ = newValue;
    }

    [[nodiscard]] BSTR Get() const noexcept { return value_; }
    [[nodiscard]] BSTR* Put() noexcept {
        Reset();
        return &value_;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return value_ != nullptr; }

private:
    BSTR value_ = nullptr;
};

class UniqueCoTaskMem {
public:
    UniqueCoTaskMem() noexcept = default;
    explicit UniqueCoTaskMem(void* mem) noexcept : mem_(mem) {}
    ~UniqueCoTaskMem() noexcept { Reset(); }

    UniqueCoTaskMem(const UniqueCoTaskMem&) = delete;
    UniqueCoTaskMem& operator=(const UniqueCoTaskMem&) = delete;

    UniqueCoTaskMem(UniqueCoTaskMem&& other) noexcept
        : mem_(std::exchange(other.mem_, nullptr)) {}

    UniqueCoTaskMem& operator=(UniqueCoTaskMem&& other) noexcept {
        if (this != &other) {
            Reset();
            mem_ = std::exchange(other.mem_, nullptr);
        }
        return *this;
    }

    void Reset(void* newMem = nullptr) noexcept {
        if (mem_ != nullptr) {
            ::CoTaskMemFree(mem_);
        }
        mem_ = newMem;
    }

    [[nodiscard]] void* Get() const noexcept { return mem_; }
    [[nodiscard]] explicit operator bool() const noexcept { return mem_ != nullptr; }

private:
    void* mem_ = nullptr;
};

class UniqueVariant {
public:
    UniqueVariant() noexcept {
        ::VariantInit(&value_);
    }

    ~UniqueVariant() noexcept {
        Reset();
    }

    UniqueVariant(const UniqueVariant&) = delete;
    UniqueVariant& operator=(const UniqueVariant&) = delete;

    void Reset() noexcept {
        ::VariantClear(&value_);
    }

    bool SetBstr(std::wstring_view text) noexcept {
        Reset();
        BSTR bstr = ::SysAllocStringLen(text.data(), static_cast<UINT>(text.size()));
        if (bstr == nullptr) {
            return false;
        }
        value_.vt = VT_BSTR;
        value_.bstrVal = bstr;
        return true;
    }

    [[nodiscard]] const VARIANT& Get() const noexcept { return value_; }
    [[nodiscard]] VARIANT* Put() noexcept {
        Reset();
        return &value_;
    }

private:
    VARIANT value_{};
};

class UniqueIcon {
public:
    UniqueIcon() noexcept = default;
    explicit UniqueIcon(HICON icon) noexcept : icon_(icon) {}
    ~UniqueIcon() noexcept { Reset(); }

    UniqueIcon(const UniqueIcon&) = delete;
    UniqueIcon& operator=(const UniqueIcon&) = delete;

    UniqueIcon(UniqueIcon&& other) noexcept
        : icon_(std::exchange(other.icon_, nullptr)) {}

    UniqueIcon& operator=(UniqueIcon&& other) noexcept {
        if (this != &other) {
            Reset();
            icon_ = std::exchange(other.icon_, nullptr);
        }
        return *this;
    }

    void Reset(HICON newIcon = nullptr) noexcept {
        if (icon_ != nullptr) {
            ::DestroyIcon(icon_);
        }
        icon_ = newIcon;
    }

    [[nodiscard]] HICON Get() const noexcept { return icon_; }
    [[nodiscard]] explicit operator bool() const noexcept { return icon_ != nullptr; }

private:
    HICON icon_ = nullptr;
};

class UniqueMenu {
public:
    UniqueMenu() noexcept = default;
    explicit UniqueMenu(HMENU menu) noexcept : menu_(menu) {}
    ~UniqueMenu() noexcept { Reset(); }

    UniqueMenu(const UniqueMenu&) = delete;
    UniqueMenu& operator=(const UniqueMenu&) = delete;

    UniqueMenu(UniqueMenu&& other) noexcept
        : menu_(std::exchange(other.menu_, nullptr)) {}

    UniqueMenu& operator=(UniqueMenu&& other) noexcept {
        if (this != &other) {
            Reset();
            menu_ = std::exchange(other.menu_, nullptr);
        }
        return *this;
    }

    void Reset(HMENU newMenu = nullptr) noexcept {
        if (menu_ != nullptr) {
            ::DestroyMenu(menu_);
        }
        menu_ = newMenu;
    }

    [[nodiscard]] HMENU Get() const noexcept { return menu_; }
    [[nodiscard]] explicit operator bool() const noexcept { return menu_ != nullptr; }

private:
    HMENU menu_ = nullptr;
};

class UniqueGdiObject {
public:
    UniqueGdiObject() noexcept = default;
    explicit UniqueGdiObject(HGDIOBJ obj) noexcept : obj_(obj) {}
    ~UniqueGdiObject() noexcept { Reset(); }

    UniqueGdiObject(const UniqueGdiObject&) = delete;
    UniqueGdiObject& operator=(const UniqueGdiObject&) = delete;

    UniqueGdiObject(UniqueGdiObject&& other) noexcept
        : obj_(std::exchange(other.obj_, nullptr)) {}

    UniqueGdiObject& operator=(UniqueGdiObject&& other) noexcept {
        if (this != &other) {
            Reset();
            obj_ = std::exchange(other.obj_, nullptr);
        }
        return *this;
    }

    void Reset(HGDIOBJ newObj = nullptr) noexcept {
        if (obj_ != nullptr) {
            ::DeleteObject(obj_);
        }
        obj_ = newObj;
    }

    [[nodiscard]] HGDIOBJ Get() const noexcept { return obj_; }
    [[nodiscard]] explicit operator bool() const noexcept { return obj_ != nullptr; }

private:
    HGDIOBJ obj_ = nullptr;
};

class UniqueMemDc {
public:
    UniqueMemDc() noexcept = default;
    explicit UniqueMemDc(HDC dc) noexcept : dc_(dc) {}
    ~UniqueMemDc() noexcept { Reset(); }

    UniqueMemDc(const UniqueMemDc&) = delete;
    UniqueMemDc& operator=(const UniqueMemDc&) = delete;

    UniqueMemDc(UniqueMemDc&& other) noexcept
        : dc_(std::exchange(other.dc_, nullptr)) {}

    UniqueMemDc& operator=(UniqueMemDc&& other) noexcept {
        if (this != &other) {
            Reset();
            dc_ = std::exchange(other.dc_, nullptr);
        }
        return *this;
    }

    void Reset(HDC newDc = nullptr) noexcept {
        if (dc_ != nullptr) {
            ::DeleteDC(dc_);
        }
        dc_ = newDc;
    }

    [[nodiscard]] HDC Get() const noexcept { return dc_; }
    [[nodiscard]] explicit operator bool() const noexcept { return dc_ != nullptr; }

private:
    HDC dc_ = nullptr;
};

class UniquePowerNotify {
public:
    UniquePowerNotify() noexcept = default;
    explicit UniquePowerNotify(HPOWERNOTIFY handle) noexcept : handle_(handle) {}
    ~UniquePowerNotify() noexcept { Reset(); }

    UniquePowerNotify(const UniquePowerNotify&) = delete;
    UniquePowerNotify& operator=(const UniquePowerNotify&) = delete;

    UniquePowerNotify(UniquePowerNotify&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    UniquePowerNotify& operator=(UniquePowerNotify&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    void Reset(HPOWERNOTIFY newHandle = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::UnregisterPowerSettingNotification(handle_);
        }
        handle_ = newHandle;
    }

    [[nodiscard]] HPOWERNOTIFY Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    HPOWERNOTIFY handle_ = nullptr;
};

class UniqueDeviceNotify {
public:
    UniqueDeviceNotify() noexcept = default;
    explicit UniqueDeviceNotify(HDEVNOTIFY handle) noexcept : handle_(handle) {}
    ~UniqueDeviceNotify() noexcept { Reset(); }

    UniqueDeviceNotify(const UniqueDeviceNotify&) = delete;
    UniqueDeviceNotify& operator=(const UniqueDeviceNotify&) = delete;

    UniqueDeviceNotify(UniqueDeviceNotify&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    UniqueDeviceNotify& operator=(UniqueDeviceNotify&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    void Reset(HDEVNOTIFY newHandle = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::UnregisterDeviceNotification(handle_);
        }
        handle_ = newHandle;
    }

    [[nodiscard]] HDEVNOTIFY Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    HDEVNOTIFY handle_ = nullptr;
};

class CoInitGuard {
public:
    explicit CoInitGuard(DWORD coInitFlags = COINIT_APARTMENTTHREADED) noexcept
        : hr_(::CoInitializeEx(nullptr, coInitFlags)) {}

    ~CoInitGuard() noexcept {
        if (SUCCEEDED(hr_)) {
            ::CoUninitialize();
        }
    }

    CoInitGuard(const CoInitGuard&) = delete;
    CoInitGuard& operator=(const CoInitGuard&) = delete;

    [[nodiscard]] HRESULT Result() const noexcept { return hr_; }
    [[nodiscard]] bool Succeeded() const noexcept { return SUCCEEDED(hr_); }

private:
    HRESULT hr_ = E_FAIL;
};

} // namespace tintide
