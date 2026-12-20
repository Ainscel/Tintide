#include "app/startup_manager.hpp"

#include "core/logger.hpp"
#include "core/raii.hpp"

#include <Windows.h>

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

namespace tintide {

namespace {

constexpr wchar_t kRunSubKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"Tintide";

std::wstring QuotePath(const std::filesystem::path& exePath) {
    std::wstring raw = exePath.wstring();
    return L"\"" + raw + L"\"";
}

std::wstring UnquotePath(const std::wstring& value) {
    std::wstring trimmed = value;
    while (!trimmed.empty() && std::iswspace(trimmed.front()) != 0) {
        trimmed.erase(trimmed.begin());
    }
    while (!trimmed.empty() && std::iswspace(trimmed.back()) != 0) {
        trimmed.pop_back();
    }
    if (trimmed.size() >= 2 && trimmed.front() == L'"' && trimmed.back() == L'"') {
        return trimmed.substr(1, trimmed.size() - 2);
    }
    return trimmed;
}

bool PathsEqualCaseInsensitive(const std::filesystem::path& a, const std::filesystem::path& b) {
    std::error_code ecA;
    std::error_code ecB;
    const std::filesystem::path normA = std::filesystem::weakly_canonical(a, ecA);
    const std::filesystem::path normB = std::filesystem::weakly_canonical(b, ecB);
    std::wstring sA = (ecA ? a : normA).wstring();
    std::wstring sB = (ecB ? b : normB).wstring();
    std::transform(sA.begin(), sA.end(), sA.begin(), [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    std::transform(sB.begin(), sB.end(), sB.begin(), [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
    return sA == sB;
}

bool ReadRunValue(std::wstring& outValue, bool& outExists) {
    outValue.clear();
    outExists = false;

    UniqueRegKey key;
    const LONG openRc = ::RegOpenKeyExW(HKEY_CURRENT_USER, kRunSubKey, 0, KEY_QUERY_VALUE, key.Put());
    if (openRc == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (openRc != ERROR_SUCCESS) {
        LogError("StartupManager", "RegOpenKeyExW(Run, KEY_QUERY_VALUE) failed: " + Logger::FormatWin32Error(static_cast<DWORD>(openRc)));
        return false;
    }

    DWORD type = 0;
    DWORD byteSize = 0;
    LONG queryRc = ::RegQueryValueExW(key.Get(), kRunValueName, nullptr, &type, nullptr, &byteSize);
    if (queryRc == ERROR_FILE_NOT_FOUND) {
        return true;
    }
    if (queryRc != ERROR_SUCCESS) {
        LogError("StartupManager", "RegQueryValueExW(size) failed: " + Logger::FormatWin32Error(static_cast<DWORD>(queryRc)));
        return false;
    }
    if (type != REG_SZ && type != REG_EXPAND_SZ) {
        LogWarn("StartupManager", "Unexpected registry value type for Tintide Run entry (" + std::to_string(type) + ").");
        return false;
    }

    std::vector<wchar_t> buf((byteSize / sizeof(wchar_t)) + 2, L'\0');
    DWORD readBytes = static_cast<DWORD>(buf.size() * sizeof(wchar_t));
    queryRc = ::RegQueryValueExW(
        key.Get(),
        kRunValueName,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(buf.data()),
        &readBytes
    );
    if (queryRc != ERROR_SUCCESS) {
        LogError("StartupManager", "RegQueryValueExW(data) failed: " + Logger::FormatWin32Error(static_cast<DWORD>(queryRc)));
        return false;
    }

    outValue.assign(buf.data());
    outExists = !outValue.empty();
    return true;
}

} // namespace

bool StartupManager::QueryEnabled(const std::filesystem::path& exePath) {
    std::wstring stored;
    bool exists = false;
    if (!ReadRunValue(stored, exists) || !exists) {
        return false;
    }
    const std::filesystem::path storedPath(UnquotePath(stored));
    if (PathsEqualCaseInsensitive(storedPath, exePath)) {
        return true;
    }
    std::error_code ec;
    return std::filesystem::exists(storedPath, ec);
}

bool StartupManager::SetEnabled(bool enabled, const std::filesystem::path& exePath) {
    UniqueRegKey key;
    const LONG openRc = ::RegCreateKeyExW(
        HKEY_CURRENT_USER,
        kRunSubKey,
        0,
        nullptr,
        REG_OPTION_NON_VOLATILE,
        KEY_SET_VALUE | KEY_QUERY_VALUE,
        nullptr,
        key.Put(),
        nullptr
    );
    if (openRc != ERROR_SUCCESS) {
        LogError("StartupManager", "RegCreateKeyExW(Run) failed: " + Logger::FormatWin32Error(static_cast<DWORD>(openRc)));
        return false;
    }

    if (enabled) {
        const std::wstring cmdLine = QuotePath(exePath);
        const DWORD byteLen = static_cast<DWORD>((cmdLine.size() + 1) * sizeof(wchar_t));
        const LONG setRc = ::RegSetValueExW(
            key.Get(),
            kRunValueName,
            0,
            REG_SZ,
            reinterpret_cast<const BYTE*>(cmdLine.c_str()),
            byteLen
        );
        if (setRc != ERROR_SUCCESS) {
            LogError("StartupManager", "RegSetValueExW(Tintide) failed: " + Logger::FormatWin32Error(static_cast<DWORD>(setRc)));
            return false;
        }
        LogInfo("StartupManager", "Enabled Windows auto-start: " + Logger::WideToUtf8(cmdLine));
        return true;
    }

    const LONG delRc = ::RegDeleteValueW(key.Get(), kRunValueName);
    if (delRc != ERROR_SUCCESS && delRc != ERROR_FILE_NOT_FOUND) {
        LogError("StartupManager", "RegDeleteValueW(Tintide) failed: " + Logger::FormatWin32Error(static_cast<DWORD>(delRc)));
        return false;
    }
    LogInfo("StartupManager", "Disabled Windows auto-start (removed HKCU\\...\\Run\\Tintide).");
    return true;
}

void StartupManager::ReconcilePathIfMoved(const std::filesystem::path& exePath) {
    std::wstring stored;
    bool exists = false;
    if (!ReadRunValue(stored, exists) || !exists) {
        return;
    }
    const std::filesystem::path storedPath(UnquotePath(stored));
    if (PathsEqualCaseInsensitive(storedPath, exePath)) {
        return;
    }

    std::error_code ec;
    if (!std::filesystem::exists(storedPath, ec)) {
        LogInfo(
            "StartupManager",
            "Detected stale portable auto-start path '" + Logger::WideToUtf8(storedPath.wstring()) +
                "'; updating to current executable path."
        );
        SetEnabled(true, exePath);
    } else {
        LogWarn(
            "StartupManager",
            "Auto-start currently points to another existing Tintide binary: '" +
                Logger::WideToUtf8(storedPath.wstring()) + "'."
        );
    }
}

} // namespace tintide
