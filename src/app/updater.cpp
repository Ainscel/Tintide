#include "app/updater.hpp"

#include "core/app_paths.hpp"
#include "core/logger.hpp"
#include "core/raii.hpp"
#include "core/version.hpp"

#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <system_error>
#include <vector>

namespace tintide {

namespace {

constexpr wchar_t kLatestReleaseApiUrl[] =
    L"https://api.github.com/repos/Ainscel/Tintide/releases/latest";
constexpr DWORD kResolveTimeoutMs = 10000;
constexpr DWORD kConnectTimeoutMs = 15000;
constexpr DWORD kSendTimeoutMs = 15000;
constexpr DWORD kReceiveTimeoutMs = 30000;
constexpr std::size_t kMaxApiResponseBytes = 2u * 1024u * 1024u; // 2 MB cap for GitHub JSON
constexpr std::uint64_t kMaxInstallerBytes = 128u * 1024u * 1024u; // 128 MB sanity cap
constexpr DWORD kDownloadChunkBytes = 32u * 1024u;

SemVer CurrentAppSemVer() noexcept {
    return SemVer{kAppVersionMajor, kAppVersionMinor, kAppVersionPatch};
}

std::wstring BuildUserAgentWide() {
    return std::wstring(L"Tintide/") + kAppVersionWide;
}

std::string FormatNtStatus(NTSTATUS status) {
    std::ostringstream oss;
    oss << "0x" << std::uppercase << std::hex << std::setw(8) << std::setfill('0')
        << static_cast<std::uint32_t>(status);
    return oss.str();
}

// 100% RAII WinHTTP handle guard with optional cooperative abort registration.
class UniqueWinHttpHandle {
public:
    UniqueWinHttpHandle() noexcept = default;
    explicit UniqueWinHttpHandle(HINTERNET handle) noexcept : handle_(handle) {}
    ~UniqueWinHttpHandle() noexcept { Reset(); }

    UniqueWinHttpHandle(const UniqueWinHttpHandle&) = delete;
    UniqueWinHttpHandle& operator=(const UniqueWinHttpHandle&) = delete;

    UniqueWinHttpHandle(UniqueWinHttpHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}

    UniqueWinHttpHandle& operator=(UniqueWinHttpHandle&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }

    void Reset(HINTERNET newHandle = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::WinHttpCloseHandle(handle_);
        }
        handle_ = newHandle;
    }

    [[nodiscard]] HINTERNET Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    HINTERNET handle_ = nullptr;
};

// Thread-safe single-close handle owner used for the active request handle so Stop()
// can unblock synchronous WinHTTP calls immediately without double-closing.
class AbortableWinHttpHandle {
public:
    AbortableWinHttpHandle(std::mutex& abortMutex, void*& activeSlot, HINTERNET handle) noexcept
        : abortMutex_(abortMutex), activeSlot_(activeSlot), handle_(handle) {
        std::lock_guard<std::mutex> lock(abortMutex_);
        activeSlot_ = this;
    }

    ~AbortableWinHttpHandle() noexcept {
        HINTERNET toClose = nullptr;
        {
            std::lock_guard<std::mutex> lock(abortMutex_);
            if (activeSlot_ == this) {
                activeSlot_ = nullptr;
            }
            toClose = std::exchange(handle_, nullptr);
        }
        if (toClose != nullptr) {
            ::WinHttpCloseHandle(toClose);
        }
    }

    AbortableWinHttpHandle(const AbortableWinHttpHandle&) = delete;
    AbortableWinHttpHandle& operator=(const AbortableWinHttpHandle&) = delete;

    [[nodiscard]] HINTERNET DetachForAbortLocked() noexcept {
        return std::exchange(handle_, nullptr);
    }

    [[nodiscard]] HINTERNET Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ != nullptr; }

private:
    std::mutex& abortMutex_;
    void*& activeSlot_;
    HINTERNET handle_ = nullptr;
};

class UniqueBCryptAlg {
public:
    UniqueBCryptAlg() noexcept = default;
    ~UniqueBCryptAlg() noexcept { Reset(); }

    UniqueBCryptAlg(const UniqueBCryptAlg&) = delete;
    UniqueBCryptAlg& operator=(const UniqueBCryptAlg&) = delete;

    void Reset(BCRYPT_ALG_HANDLE h = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::BCryptCloseAlgorithmProvider(handle_, 0);
        }
        handle_ = h;
    }

    [[nodiscard]] BCRYPT_ALG_HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] BCRYPT_ALG_HANDLE* Put() noexcept {
        Reset();
        return &handle_;
    }

private:
    BCRYPT_ALG_HANDLE handle_ = nullptr;
};

class UniqueBCryptHash {
public:
    UniqueBCryptHash() noexcept = default;
    ~UniqueBCryptHash() noexcept { Reset(); }

    UniqueBCryptHash(const UniqueBCryptHash&) = delete;
    UniqueBCryptHash& operator=(const UniqueBCryptHash&) = delete;

    void Reset(BCRYPT_HASH_HANDLE h = nullptr) noexcept {
        if (handle_ != nullptr) {
            ::BCryptDestroyHash(handle_);
        }
        handle_ = h;
    }

    [[nodiscard]] BCRYPT_HASH_HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] BCRYPT_HASH_HANDLE* Put() noexcept {
        Reset();
        return &handle_;
    }

private:
    BCRYPT_HASH_HANDLE handle_ = nullptr;
};

class CngSha256Hasher {
public:
    bool Initialize(std::string& outError) {
        NTSTATUS st = ::BCryptOpenAlgorithmProvider(alg_.Put(), BCRYPT_SHA256_ALGORITHM, nullptr, 0);
        if (!BCRYPT_SUCCESS(st)) {
            outError = "BCryptOpenAlgorithmProvider(SHA256) failed: " + FormatNtStatus(st);
            return false;
        }

        DWORD cbHashObject = 0;
        DWORD cbResult = 0;
        st = ::BCryptGetProperty(
            alg_.Get(),
            BCRYPT_OBJECT_LENGTH,
            reinterpret_cast<PUCHAR>(&cbHashObject),
            sizeof(cbHashObject),
            &cbResult,
            0
        );
        if (!BCRYPT_SUCCESS(st) || cbHashObject == 0) {
            outError = "BCryptGetProperty(BCRYPT_OBJECT_LENGTH) failed: " + FormatNtStatus(st);
            return false;
        }

        DWORD cbHash = 0;
        st = ::BCryptGetProperty(
            alg_.Get(),
            BCRYPT_HASH_LENGTH,
            reinterpret_cast<PUCHAR>(&cbHash),
            sizeof(cbHash),
            &cbResult,
            0
        );
        if (!BCRYPT_SUCCESS(st) || cbHash != 32u) {
            outError = "BCryptGetProperty(BCRYPT_HASH_LENGTH) failed: " + FormatNtStatus(st);
            return false;
        }

        hashObject_.assign(cbHashObject, 0);
        st = ::BCryptCreateHash(
            alg_.Get(),
            hash_.Put(),
            hashObject_.data(),
            static_cast<ULONG>(hashObject_.size()),
            nullptr,
            0,
            0
        );
        if (!BCRYPT_SUCCESS(st)) {
            outError = "BCryptCreateHash failed: " + FormatNtStatus(st);
            return false;
        }
        return true;
    }

    bool Update(const void* data, DWORD size, std::string& outError) {
        if (size == 0) {
            return true;
        }
        const NTSTATUS st = ::BCryptHashData(
            hash_.Get(),
            static_cast<PUCHAR>(const_cast<void*>(data)),
            size,
            0
        );
        if (!BCRYPT_SUCCESS(st)) {
            outError = "BCryptHashData failed: " + FormatNtStatus(st);
            return false;
        }
        return true;
    }

    bool FinalizeHex(std::string& outHex, std::string& outError) {
        std::array<UCHAR, 32> digest{};
        const NTSTATUS st = ::BCryptFinishHash(
            hash_.Get(),
            digest.data(),
            static_cast<ULONG>(digest.size()),
            0
        );
        if (!BCRYPT_SUCCESS(st)) {
            outError = "BCryptFinishHash failed: " + FormatNtStatus(st);
            return false;
        }

        static constexpr char kHexDigits[] = "0123456789abcdef";
        outHex.clear();
        outHex.reserve(64);
        for (UCHAR byte : digest) {
            outHex.push_back(kHexDigits[(byte >> 4u) & 0x0Fu]);
            outHex.push_back(kHexDigits[byte & 0x0Fu]);
        }
        return true;
    }

private:
    UniqueBCryptAlg alg_;
    std::vector<UCHAR> hashObject_;
    UniqueBCryptHash hash_;
};

bool ComputeFileSha256Hex(const std::filesystem::path& filePath, std::string& outHex, std::string& outError) {
    UniqueHandle file(::CreateFileW(
        filePath.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr
    ));
    if (!file) {
        outError = "CreateFileW(read) failed: " + Logger::FormatWin32Error(::GetLastError());
        return false;
    }

    CngSha256Hasher hasher;
    if (!hasher.Initialize(outError)) {
        return false;
    }

    std::vector<UCHAR> buf(kDownloadChunkBytes);
    while (true) {
        DWORD bytesRead = 0;
        if (!::ReadFile(file.Get(), buf.data(), static_cast<DWORD>(buf.size()), &bytesRead, nullptr)) {
            outError = "ReadFile failed: " + Logger::FormatWin32Error(::GetLastError());
            return false;
        }
        if (bytesRead == 0) {
            break;
        }
        if (!hasher.Update(buf.data(), bytesRead, outError)) {
            return false;
        }
    }

    return hasher.FinalizeHex(outHex, outError);
}

struct CrackedHttpsUrl {
    std::wstring host;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    std::wstring pathAndQuery;
};

bool CrackHttpsUrl(std::wstring_view url, CrackedHttpsUrl& out) {
    URL_COMPONENTSW comps{};
    comps.dwStructSize = sizeof(comps);
    comps.dwHostNameLength = static_cast<DWORD>(-1);
    comps.dwUrlPathLength = static_cast<DWORD>(-1);
    comps.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!::WinHttpCrackUrl(url.data(), static_cast<DWORD>(url.size()), 0, &comps)) {
        return false;
    }
    if (comps.nScheme != INTERNET_SCHEME_HTTPS || comps.lpszHostName == nullptr || comps.dwHostNameLength == 0) {
        return false;
    }

    out.host.assign(comps.lpszHostName, comps.dwHostNameLength);
    out.port = comps.nPort;
    out.pathAndQuery.clear();
    if (comps.lpszUrlPath != nullptr && comps.dwUrlPathLength > 0) {
        out.pathAndQuery.append(comps.lpszUrlPath, comps.dwUrlPathLength);
    } else {
        out.pathAndQuery = L"/";
    }
    if (comps.lpszExtraInfo != nullptr && comps.dwExtraInfoLength > 0) {
        out.pathAndQuery.append(comps.lpszExtraInfo, comps.dwExtraInfoLength);
    }
    return true;
}

std::wstring FormatWinHttpFailureMessage(DWORD err, bool isDownload) {
    const wchar_t* prefix = isDownload ? L"下载更新失败：" : L"检查更新失败：";
    switch (err) {
        case ERROR_WINHTTP_TIMEOUT:
            return std::wstring(prefix) + L"连接 GitHub 超时，请检查网络或代理设置";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
            return std::wstring(prefix) + L"无法解析 GitHub 域名，请检查网络或 DNS";
        case ERROR_WINHTTP_CANNOT_CONNECT:
        case ERROR_WINHTTP_CONNECTION_ERROR:
            return std::wstring(prefix) + L"无法连接到 GitHub，请检查网络或系统代理";
        case ERROR_WINHTTP_SECURE_FAILURE:
            return std::wstring(prefix) + L"HTTPS 安全校验失败，请检查系统时间或代理证书";
        default:
            return std::wstring(prefix) + L"网络异常（错误码 " + std::to_wstring(err) + L"），可前往 GitHub 手动下载";
    }
}

bool ConfigureWinHttpSession(HINTERNET session) {
    if (!::WinHttpSetTimeouts(session, kResolveTimeoutMs, kConnectTimeoutMs, kSendTimeoutMs, kReceiveTimeoutMs)) {
        LogWarn("Updater", "WinHttpSetTimeouts failed: " + Logger::FormatWin32Error(::GetLastError()));
    }

    DWORD secureProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    if (!::WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &secureProtocols, sizeof(secureProtocols))) {
        secureProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        if (!::WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &secureProtocols, sizeof(secureProtocols))) {
            LogWarn("Updater", "WinHttpSetOption(SECURE_PROTOCOLS) failed: " + Logger::FormatWin32Error(::GetLastError()));
        }
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    if (!::WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy))) {
        LogWarn("Updater", "WinHttpSetOption(REDIRECT_POLICY) failed: " + Logger::FormatWin32Error(::GetLastError()));
    }
    return true;
}

bool QueryFinalRequestUrl(HINTERNET request, std::string& outUrlUtf8) {
    DWORD byteLen = 0;
    ::WinHttpQueryOption(request, WINHTTP_OPTION_URL, nullptr, &byteLen);
    if (byteLen < sizeof(wchar_t)) {
        return false;
    }
    std::wstring wide(byteLen / sizeof(wchar_t), L'\0');
    if (!::WinHttpQueryOption(request, WINHTTP_OPTION_URL, wide.data(), &byteLen)) {
        return false;
    }
    while (!wide.empty() && wide.back() == L'\0') {
        wide.pop_back();
    }
    outUrlUtf8 = Logger::WideToUtf8(wide);
    return !outUrlUtf8.empty();
}

bool QueryHttpStatusCode(HINTERNET request, DWORD& outStatus) {
    DWORD size = sizeof(outStatus);
    return ::WinHttpQueryHeaders(
        request,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX,
        &outStatus,
        &size,
        WINHTTP_NO_HEADER_INDEX
    ) != FALSE;
}

std::uint64_t QueryContentLength(HINTERNET request) {
    wchar_t buf[64]{};
    DWORD size = sizeof(buf);
    if (!::WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_CONTENT_LENGTH,
            WINHTTP_HEADER_NAME_BY_INDEX,
            buf,
            &size,
            WINHTTP_NO_HEADER_INDEX)) {
        return 0;
    }
    try {
        return std::stoull(std::wstring(buf));
    } catch (...) {
        return 0;
    }
}

bool IsRateLimitExhausted(HINTERNET request) {
    wchar_t buf[32]{};
    DWORD size = sizeof(buf);
    if (!::WinHttpQueryHeaders(
            request,
            WINHTTP_QUERY_CUSTOM,
            L"X-RateLimit-Remaining",
            buf,
            &size,
            WINHTTP_NO_HEADER_INDEX)) {
        return false;
    }
    return std::wstring_view(buf) == L"0";
}

} // namespace

void Updater::Start(HWND hostHwnd, UINT statusMsg) {
    Stop();
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        hostHwnd_ = hostHwnd;
        statusMsg_ = statusMsg;
        stopRequested_ = false;
        running_ = true;
        busy_ = false;
        pendingJob_ = PendingJob::None;
    }
    worker_ = std::thread(&Updater::WorkerLoop, this);
    LogInfo("Updater", "Background updater engine started (GitHub Releases native digest mode).");
}

void Updater::Stop() {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!running_) {
            return;
        }
        stopRequested_ = true;
    }
    jobCv_.notify_all();

    // Immediately abort any blocking WinHTTP call so shutdown never waits on network timeouts.
    HINTERNET handleToAbort = nullptr;
    {
        std::lock_guard<std::mutex> lock(abortMutex_);
        if (activeWinHttpHandle_ != nullptr) {
            handleToAbort = static_cast<AbortableWinHttpHandle*>(activeWinHttpHandle_)->DetachForAbortLocked();
        }
    }
    if (handleToAbort != nullptr) {
        ::WinHttpCloseHandle(handleToAbort);
    }

    if (worker_.joinable()) {
        worker_.join();
    }

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        running_ = false;
        busy_ = false;
        pendingJob_ = PendingJob::None;
        hostHwnd_ = nullptr;
        statusMsg_ = 0;
    }
    LogInfo("Updater", "Background updater engine stopped cleanly.");
}

void Updater::CheckForUpdatesAsync(bool isManual) {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!running_ || stopRequested_) {
            return;
        }
        if (busy_ || pendingJob_ != PendingJob::None) {
            LogDebug("Updater", "CheckForUpdatesAsync ignored because another update job is already active.");
            return;
        }
        if (status_.phase == UpdatePhase::Downloading ||
            status_.phase == UpdatePhase::Verifying ||
            status_.phase == UpdatePhase::LaunchingInstaller) {
            return;
        }
        pendingJob_ = isManual ? PendingJob::CheckManual : PendingJob::CheckAuto;
        if (isManual) {
            status_.phase = UpdatePhase::Checking;
            status_.autoLaunchPending = false;
            status_.errorMessage.clear();
            status_.detailMessage.clear();
            NotifyHostWindow();
        }
    }
    jobCv_.notify_one();
}

void Updater::DownloadAndInstallAsync() {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!running_ || stopRequested_) {
            return;
        }
        if (busy_ || pendingJob_ != PendingJob::None) {
            return;
        }
        if (!availableRelease_.has_value()) {
            return;
        }
        pendingJob_ = PendingJob::DownloadAndPrepare;
        status_.phase = UpdatePhase::Downloading;
        status_.autoLaunchPending = false;
        status_.downloadedBytes = 0;
        status_.totalBytes = availableRelease_->sizeBytes;
        status_.errorMessage.clear();
        status_.detailMessage.clear();
        NotifyHostWindow();
    }
    jobCv_.notify_one();
}

void Updater::LaunchVerifiedInstaller() {
    std::filesystem::path installerPath;
    std::string expectedSha256;
    std::string tagName;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (verifiedInstallerPath_.empty() || !availableRelease_.has_value()) {
            LogWarn("Updater", "LaunchVerifiedInstaller called without a verified installer ready.");
            return;
        }
        installerPath = verifiedInstallerPath_;
        expectedSha256 = availableRelease_->expectedSha256Hex;
        tagName = availableRelease_->tagName;
        status_.phase = UpdatePhase::LaunchingInstaller;
        status_.autoLaunchPending = false;
        status_.errorMessage.clear();
        status_.detailMessage = L"正在拉起安装程序，请在系统提示中允许管理员权限…";
    }
    NotifyHostWindow();

    // Final defense-in-depth SHA-256 verification immediately before ShellExecuteExW.
    std::string actualHex;
    std::string hashErr;
    if (!ComputeFileSha256Hex(installerPath, actualHex, hashErr) || actualHex != expectedSha256) {
        LogError(
            "Updater",
            "Pre-launch SHA-256 verification failed for '" + Logger::WideToUtf8(installerPath.wstring()) +
                "': expected=" + expectedSha256 + ", actual=" + actualHex +
                (hashErr.empty() ? "" : (" (" + hashErr + ")"))
        );
        std::error_code rmEc;
        std::filesystem::remove(installerPath, rmEc);
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            verifiedInstallerPath_.clear();
            status_.phase = UpdatePhase::Failed;
            status_.detailMessage.clear();
            status_.errorMessage = L"安装包完整性校验失败，请点击重试重新下载";
        }
        NotifyHostWindow();
        return;
    }

    const std::wstring exePathW = installerPath.wstring();
    const std::wstring paramsW = L"/SILENT /SUPPRESSMSGBOXES /NORESTART";
    LogInfo(
        "Updater",
        "Launching verified installer " + tagName + " via ShellExecuteExW: '" +
            Logger::WideToUtf8(exePathW) + "' " + Logger::WideToUtf8(paramsW)
    );

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = exePathW.c_str();
    sei.lpParameters = paramsW.c_str();
    sei.nShow = SW_SHOWNORMAL;

    if (!::ShellExecuteExW(&sei)) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_CANCELLED) {
            LogInfo("Updater", "User cancelled UAC elevation prompt for installer " + tagName + "; keeping running Tintide active.");
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                status_.phase = UpdatePhase::ReadyToInstall;
                status_.errorMessage.clear();
                status_.detailMessage = L"已取消管理员授权，点击「立即安装」可随时完成更新";
            }
            NotifyHostWindow();
            return;
        }

        LogError(
            "Updater",
            "ShellExecuteExW failed for installer '" + Logger::WideToUtf8(exePathW) + "': " +
                Logger::FormatWin32Error(err)
        );
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            status_.phase = UpdatePhase::Failed;
            status_.detailMessage.clear();
            status_.errorMessage = L"无法启动安装程序（错误码 " + std::to_wstring(err) + L"），可前往 GitHub 手动下载";
        }
        NotifyHostWindow();
        return;
    }

    LogInfo(
        "Updater",
        "Installer process accepted elevation and started cleanly; waiting for installer PrepareToInstall (--quit) handoff."
    );
}

UpdateStatus Updater::CurrentStatus() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return status_;
}

bool Updater::ConsumeAutoLaunchPending() {
    std::lock_guard<std::mutex> lock(stateMutex_);
    const bool pending = status_.autoLaunchPending;
    status_.autoLaunchPending = false;
    return pending;
}

void Updater::WorkerLoop() {
    CleanupStaleUpdateCache();

    while (true) {
        PendingJob job = PendingJob::None;
        {
            std::unique_lock<std::mutex> lock(stateMutex_);
            jobCv_.wait(lock, [this]() {
                return stopRequested_ || pendingJob_ != PendingJob::None;
            });
            if (stopRequested_) {
                break;
            }
            job = pendingJob_;
            pendingJob_ = PendingJob::None;
            busy_ = true;
        }

        switch (job) {
            case PendingJob::CheckAuto:
                RunCheckJob(false);
                break;
            case PendingJob::CheckManual:
                RunCheckJob(true);
                break;
            case PendingJob::DownloadAndPrepare:
                RunDownloadAndVerifyJob();
                break;
            case PendingJob::None:
                break;
        }

        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            busy_ = false;
        }
    }
}

void Updater::CleanupStaleUpdateCache() {
    const std::filesystem::path updatesDir = GetUpdatesDirectory();
    std::error_code ec;
    if (!std::filesystem::exists(updatesDir, ec) || ec) {
        return;
    }

    const SemVer currentVer = CurrentAppSemVer();
    int removedCount = 0;
    for (const auto& entry : std::filesystem::directory_iterator(updatesDir, ec)) {
        if (ec) {
            LogWarn("Updater", "Error iterating updates cache directory: " + ec.message());
            break;
        }
        std::error_code fileEc;
        if (!entry.is_regular_file(fileEc) || fileEc) {
            continue;
        }
        const std::string nameUtf8 = Logger::WideToUtf8(entry.path().filename().wstring());
        if (!ShouldDeleteCachedUpdateFile(nameUtf8, currentVer)) {
            continue;
        }
        if (std::filesystem::remove(entry.path(), fileEc) && !fileEc) {
            ++removedCount;
            LogInfo("Updater", "Cleaned up stale update cache file: " + nameUtf8);
        } else {
            LogWarn(
                "Updater",
                "Failed to remove stale update cache file '" + nameUtf8 + "': " + fileEc.message()
            );
        }
    }

    if (removedCount > 0) {
        LogInfo("Updater", "Startup update cache cleanup removed " + std::to_string(removedCount) + " file(s).");
    }
}

void Updater::RunCheckJob(bool isManual) {
    LogInfo(
        "Updater",
        std::string("Checking GitHub Releases for updates (mode=") + (isManual ? "manual" : "auto") +
            ", current=" + FormatSemVerTag(CurrentAppSemVer()) + ")..."
    );

    auto reportCheckFailure = [this, isManual](const std::wstring& uiMessage) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (stopRequested_) {
            return;
        }
        if (!isManual) {
            // Silent background auto-check failure never nags offline users or clobbers known updates.
            return;
        }
        status_.phase = UpdatePhase::Failed;
        status_.autoLaunchPending = false;
        status_.detailMessage.clear();
        status_.errorMessage = uiMessage;
        NotifyHostWindow();
    };

    const std::wstring userAgent = BuildUserAgentWide();
    UniqueWinHttpHandle session(::WinHttpOpen(
        userAgent.c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    ));
    if (!session) {
        const DWORD err = ::GetLastError();
        LogError("Updater", "WinHttpOpen(check) failed: " + Logger::FormatWin32Error(err));
        reportCheckFailure(FormatWinHttpFailureMessage(err, false));
        return;
    }
    ConfigureWinHttpSession(session.Get());

    CrackedHttpsUrl cracked{};
    if (!CrackHttpsUrl(kLatestReleaseApiUrl, cracked)) {
        LogError("Updater", "WinHttpCrackUrl failed for GitHub API URL.");
        reportCheckFailure(L"检查更新失败：内部地址解析异常");
        return;
    }

    UniqueWinHttpHandle connect(::WinHttpConnect(session.Get(), cracked.host.c_str(), cracked.port, 0));
    if (!connect) {
        const DWORD err = ::GetLastError();
        LogError("Updater", "WinHttpConnect(api.github.com) failed: " + Logger::FormatWin32Error(err));
        reportCheckFailure(FormatWinHttpFailureMessage(err, false));
        return;
    }

    HINTERNET rawReq = ::WinHttpOpenRequest(
        connect.Get(),
        L"GET",
        cracked.pathAndQuery.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE
    );
    if (rawReq == nullptr) {
        const DWORD err = ::GetLastError();
        LogError("Updater", "WinHttpOpenRequest(check) failed: " + Logger::FormatWin32Error(err));
        reportCheckFailure(FormatWinHttpFailureMessage(err, false));
        return;
    }
    AbortableWinHttpHandle request(abortMutex_, activeWinHttpHandle_, rawReq);

    DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
    ::WinHttpSetOption(request.Get(), WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));

    const wchar_t* headers =
        L"Accept: application/vnd.github+json\r\n"
        L"X-GitHub-Api-Version: 2022-11-28\r\n";

    if (!::WinHttpSendRequest(
            request.Get(),
            headers,
            static_cast<DWORD>(-1L),
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0)) {
        const DWORD err = ::GetLastError();
        if (!stopRequested_) {
            LogError("Updater", "WinHttpSendRequest(check) failed: " + Logger::FormatWin32Error(err));
            reportCheckFailure(FormatWinHttpFailureMessage(err, false));
        }
        return;
    }

    if (!::WinHttpReceiveResponse(request.Get(), nullptr)) {
        const DWORD err = ::GetLastError();
        if (!stopRequested_) {
            LogError("Updater", "WinHttpReceiveResponse(check) failed: " + Logger::FormatWin32Error(err));
            reportCheckFailure(FormatWinHttpFailureMessage(err, false));
        }
        return;
    }

    std::string finalUrl;
    if (!QueryFinalRequestUrl(request.Get(), finalUrl) || !IsAllowedGitHubHttpsUrl(finalUrl)) {
        LogError("Updater", "Rejected unexpected final URL after redirect during update check: '" + finalUrl + "'.");
        reportCheckFailure(L"检查更新失败：重定向目标域名不受信任");
        return;
    }

    DWORD httpStatus = 0;
    if (!QueryHttpStatusCode(request.Get(), httpStatus)) {
        const DWORD err = ::GetLastError();
        LogError("Updater", "WinHttpQueryHeaders(STATUS_CODE) failed: " + Logger::FormatWin32Error(err));
        reportCheckFailure(FormatWinHttpFailureMessage(err, false));
        return;
    }

    if (httpStatus == 404) {
        LogInfo("Updater", "GitHub /releases/latest returned HTTP 404 (no published stable release yet).");
        reportCheckFailure(L"仓库暂无已发布的正式版本");
        return;
    }
    if (httpStatus == 403 || httpStatus == 429) {
        const bool rateLimited = (httpStatus == 429) || IsRateLimitExhausted(request.Get());
        LogWarn(
            "Updater",
            "GitHub /releases/latest returned HTTP " + std::to_string(httpStatus) +
                (rateLimited ? " (rate limited)." : ".")
        );
        reportCheckFailure(
            rateLimited
                ? L"GitHub API 访问频率受限，请稍后再试"
                : (L"检查更新失败：GitHub 返回 HTTP " + std::to_wstring(httpStatus))
        );
        return;
    }
    if (httpStatus != 200) {
        LogError("Updater", "GitHub /releases/latest returned unexpected HTTP status " + std::to_string(httpStatus) + ".");
        reportCheckFailure(L"检查更新失败：GitHub 返回 HTTP " + std::to_wstring(httpStatus));
        return;
    }

    std::string body;
    body.reserve(16384);
    while (!stopRequested_) {
        DWORD avail = 0;
        if (!::WinHttpQueryDataAvailable(request.Get(), &avail)) {
            const DWORD err = ::GetLastError();
            if (!stopRequested_) {
                LogError("Updater", "WinHttpQueryDataAvailable(check) failed: " + Logger::FormatWin32Error(err));
                reportCheckFailure(FormatWinHttpFailureMessage(err, false));
            }
            return;
        }
        if (avail == 0) {
            break;
        }
        if (body.size() + avail > kMaxApiResponseBytes) {
            LogError("Updater", "GitHub release JSON response exceeded 2 MB safety limit.");
            reportCheckFailure(L"检查更新失败：服务器响应数据异常过大");
            return;
        }
        const std::size_t oldSize = body.size();
        body.resize(oldSize + avail);
        DWORD readBytes = 0;
        if (!::WinHttpReadData(request.Get(), body.data() + oldSize, avail, &readBytes)) {
            const DWORD err = ::GetLastError();
            if (!stopRequested_) {
                LogError("Updater", "WinHttpReadData(check) failed: " + Logger::FormatWin32Error(err));
                reportCheckFailure(FormatWinHttpFailureMessage(err, false));
            }
            return;
        }
        body.resize(oldSize + readBytes);
        if (readBytes == 0) {
            break;
        }
    }

    if (stopRequested_) {
        return;
    }

    const ReleaseParseResult parsed = ParseGitHubLatestReleaseJson(body);
    if (!parsed.ok) {
        LogError(
            "Updater",
            "GitHub release payload rejected (code=" + std::to_string(static_cast<int>(parsed.errorCode)) +
                "): " + parsed.errorMessage
        );
        if (parsed.errorCode == ReleaseParseError::MissingOrInvalidDigest) {
            reportCheckFailure(L"检测到发布包缺少有效 SHA-256 摘要，已拒绝更新");
        } else if (parsed.errorCode == ReleaseParseError::MissingInstallerAsset) {
            reportCheckFailure(L"最新版本未包含适配的 Windows 安装程序");
        } else {
            reportCheckFailure(L"检查更新失败：发布信息解析异常");
        }
        return;
    }

    const SemVer currentVer = CurrentAppSemVer();
    if (!IsUpdateAvailable(currentVer, parsed.release.version)) {
        LogInfo(
            "Updater",
            "Already up to date (current=" + FormatSemVerTag(currentVer) +
                ", latest=" + parsed.release.tagName + ")."
        );
        std::lock_guard<std::mutex> lock(stateMutex_);
        availableRelease_.reset();
        verifiedInstallerPath_.clear();
        status_.phase = UpdatePhase::UpToDate;
        status_.hasAvailableUpdate = false;
        status_.autoLaunchPending = false;
        status_.availableTagName.clear();
        status_.releasePageUrl = parsed.release.releasePageUrl;
        status_.downloadedBytes = 0;
        status_.totalBytes = 0;
        status_.detailMessage.clear();
        status_.errorMessage.clear();
        NotifyHostWindow();
        return;
    }

    // Check if the verified installer for this release is already cached on disk.
    const std::filesystem::path cachedPath =
        GetUpdatesDirectory() / Logger::Utf8ToWide(parsed.release.assetName);
    bool cachedVerified = false;
    std::error_code existEc;
    if (std::filesystem::exists(cachedPath, existEc) && !existEc) {
        std::string cachedHex;
        std::string hashErr;
        if (ComputeFileSha256Hex(cachedPath, cachedHex, hashErr) &&
            cachedHex == parsed.release.expectedSha256Hex) {
            cachedVerified = true;
            LogInfo(
                "Updater",
                "Found already-downloaded and SHA-256 verified installer in cache: " +
                    Logger::WideToUtf8(cachedPath.wstring())
            );
        }
    }

    LogInfo(
        "Updater",
        "Update available: " + FormatSemVerTag(currentVer) + " -> " + parsed.release.tagName +
            " (asset=" + parsed.release.assetName + ", size=" + std::to_string(parsed.release.sizeBytes) +
            " bytes, sha256=" + parsed.release.expectedSha256Hex + ")."
    );

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        availableRelease_ = parsed.release;
        verifiedInstallerPath_ = cachedVerified ? cachedPath : std::filesystem::path{};
        status_.phase = cachedVerified ? UpdatePhase::ReadyToInstall : UpdatePhase::UpdateAvailable;
        status_.hasAvailableUpdate = true;
        status_.autoLaunchPending = false;
        status_.availableTagName = parsed.release.tagName;
        status_.releasePageUrl = parsed.release.releasePageUrl;
        status_.downloadedBytes = cachedVerified ? parsed.release.sizeBytes : 0;
        status_.totalBytes = parsed.release.sizeBytes;
        status_.detailMessage = cachedVerified
            ? (L"新版本 " + Logger::Utf8ToWide(parsed.release.tagName) + L" 已下载并完成 SHA-256 校验")
            : L"";
        status_.errorMessage.clear();
        NotifyHostWindow();
    }
}

void Updater::RunDownloadAndVerifyJob() {
    ReleaseAssetInfo release{};
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (!availableRelease_.has_value()) {
            return;
        }
        release = *availableRelease_;
    }

    auto reportDownloadFailure = [this](const std::wstring& uiMessage) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (stopRequested_) {
            return;
        }
        status_.phase = UpdatePhase::Failed;
        status_.autoLaunchPending = false;
        status_.detailMessage.clear();
        status_.errorMessage = uiMessage;
        NotifyHostWindow();
    };

    const std::filesystem::path updatesDir = GetUpdatesDirectory();
    std::error_code dirEc;
    std::filesystem::create_directories(updatesDir, dirEc);
    if (dirEc) {
        LogError(
            "Updater",
            "Failed to create updates directory '" + Logger::WideToUtf8(updatesDir.wstring()) +
                "': " + dirEc.message()
        );
        reportDownloadFailure(L"下载更新失败：无法创建本地缓存目录");
        return;
    }

    const std::filesystem::path finalPath = updatesDir / Logger::Utf8ToWide(release.assetName);
    const std::filesystem::path partPath = updatesDir / Logger::Utf8ToWide(release.assetName + ".part");

    // Fast path: reuse existing cached installer if SHA-256 matches GitHub's native digest.
    std::error_code existEc;
    if (std::filesystem::exists(finalPath, existEc) && !existEc) {
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            status_.phase = UpdatePhase::Verifying;
            NotifyHostWindow();
        }
        std::string existingHex;
        std::string hashErr;
        if (ComputeFileSha256Hex(finalPath, existingHex, hashErr) &&
            existingHex == release.expectedSha256Hex) {
            LogInfo(
                "Updater",
                "Reusing cached verified installer '" + Logger::WideToUtf8(finalPath.wstring()) +
                    "' (sha256=" + existingHex + ")."
            );
            std::lock_guard<std::mutex> lock(stateMutex_);
            verifiedInstallerPath_ = finalPath;
            status_.phase = UpdatePhase::ReadyToInstall;
            status_.autoLaunchPending = true;
            status_.downloadedBytes = release.sizeBytes;
            status_.totalBytes = release.sizeBytes;
            status_.detailMessage = L"新版本 " + Logger::Utf8ToWide(release.tagName) + L" 校验通过，正在准备安装";
            status_.errorMessage.clear();
            NotifyHostWindow();
            return;
        }
        LogWarn(
            "Updater",
            "Cached installer '" + Logger::WideToUtf8(finalPath.wstring()) +
                "' failed SHA-256 check; removing and re-downloading."
        );
        std::error_code rmEc;
        std::filesystem::remove(finalPath, rmEc);
    }

    LogInfo(
        "Updater",
        "Downloading installer " + release.tagName + " from '" + release.downloadUrl + "' to '" +
            Logger::WideToUtf8(partPath.wstring()) + "'..."
    );

    if (!IsAllowedGitHubHttpsUrl(release.downloadUrl)) {
        LogError("Updater", "Blocked download from disallowed URL: '" + release.downloadUrl + "'.");
        reportDownloadFailure(L"下载更新失败：下载地址不在官方白名单内");
        return;
    }

    const std::wstring userAgent = BuildUserAgentWide();
    UniqueWinHttpHandle session(::WinHttpOpen(
        userAgent.c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0
    ));
    if (!session) {
        const DWORD err = ::GetLastError();
        LogError("Updater", "WinHttpOpen(download) failed: " + Logger::FormatWin32Error(err));
        reportDownloadFailure(FormatWinHttpFailureMessage(err, true));
        return;
    }
    ConfigureWinHttpSession(session.Get());

    const std::wstring downloadUrlW = Logger::Utf8ToWide(release.downloadUrl);
    CrackedHttpsUrl cracked{};
    if (!CrackHttpsUrl(downloadUrlW, cracked)) {
        LogError("Updater", "WinHttpCrackUrl failed for download URL.");
        reportDownloadFailure(L"下载更新失败：下载地址格式无效");
        return;
    }

    UniqueWinHttpHandle connect(::WinHttpConnect(session.Get(), cracked.host.c_str(), cracked.port, 0));
    if (!connect) {
        const DWORD err = ::GetLastError();
        LogError("Updater", "WinHttpConnect(download) failed: " + Logger::FormatWin32Error(err));
        reportDownloadFailure(FormatWinHttpFailureMessage(err, true));
        return;
    }

    HINTERNET rawReq = ::WinHttpOpenRequest(
        connect.Get(),
        L"GET",
        cracked.pathAndQuery.c_str(),
        nullptr,
        WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE
    );
    if (rawReq == nullptr) {
        const DWORD err = ::GetLastError();
        LogError("Updater", "WinHttpOpenRequest(download) failed: " + Logger::FormatWin32Error(err));
        reportDownloadFailure(FormatWinHttpFailureMessage(err, true));
        return;
    }
    AbortableWinHttpHandle request(abortMutex_, activeWinHttpHandle_, rawReq);

    if (!::WinHttpSendRequest(
            request.Get(),
            L"Accept: application/octet-stream\r\n",
            static_cast<DWORD>(-1L),
            WINHTTP_NO_REQUEST_DATA,
            0,
            0,
            0)) {
        const DWORD err = ::GetLastError();
        if (!stopRequested_) {
            LogError("Updater", "WinHttpSendRequest(download) failed: " + Logger::FormatWin32Error(err));
            reportDownloadFailure(FormatWinHttpFailureMessage(err, true));
        }
        return;
    }

    if (!::WinHttpReceiveResponse(request.Get(), nullptr)) {
        const DWORD err = ::GetLastError();
        if (!stopRequested_) {
            LogError("Updater", "WinHttpReceiveResponse(download) failed: " + Logger::FormatWin32Error(err));
            reportDownloadFailure(FormatWinHttpFailureMessage(err, true));
        }
        return;
    }

    std::string finalUrl;
    if (!QueryFinalRequestUrl(request.Get(), finalUrl) || !IsAllowedGitHubHttpsUrl(finalUrl)) {
        LogError("Updater", "Blocked installer download after untrusted redirect: '" + finalUrl + "'.");
        reportDownloadFailure(L"下载更新失败：重定向目标域名不受信任");
        return;
    }

    DWORD httpStatus = 0;
    if (!QueryHttpStatusCode(request.Get(), httpStatus) || httpStatus != 200) {
        LogError("Updater", "Installer download returned unexpected HTTP status " + std::to_string(httpStatus) + ".");
        reportDownloadFailure(L"下载更新失败：服务器返回 HTTP " + std::to_wstring(httpStatus));
        return;
    }

    const std::uint64_t contentLength = QueryContentLength(request.Get());
    const std::uint64_t effectiveTotal = (contentLength > 0) ? contentLength : release.sizeBytes;
    if (effectiveTotal > kMaxInstallerBytes) {
        LogError("Updater", "Installer Content-Length exceeds 128 MB safety cap: " + std::to_string(effectiveTotal));
        reportDownloadFailure(L"下载更新失败：安装包体积异常");
        return;
    }

    CngSha256Hasher hasher;
    std::string hashErr;
    if (!hasher.Initialize(hashErr)) {
        LogError("Updater", "Failed to initialize CNG SHA-256 hasher: " + hashErr);
        reportDownloadFailure(L"下载更新失败：系统校验组件初始化异常");
        return;
    }

    auto removePartFile = [&partPath]() {
        std::error_code rmEc;
        std::filesystem::remove(partPath, rmEc);
    };

    UniqueHandle outFile(::CreateFileW(
        partPath.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    ));
    if (!outFile) {
        const DWORD err = ::GetLastError();
        LogError(
            "Updater",
            "CreateFileW(write '" + Logger::WideToUtf8(partPath.wstring()) + "') failed: " +
                Logger::FormatWin32Error(err)
        );
        reportDownloadFailure(L"下载更新失败：无法写入本地临时文件");
        return;
    }

    std::vector<UCHAR> chunk(kDownloadChunkBytes);
    std::uint64_t downloaded = 0;
    auto lastUiNotify = std::chrono::steady_clock::now();
    int lastNotifiedPct = -1;

    while (!stopRequested_) {
        DWORD readBytes = 0;
        if (!::WinHttpReadData(request.Get(), chunk.data(), static_cast<DWORD>(chunk.size()), &readBytes)) {
            const DWORD err = ::GetLastError();
            outFile.Reset();
            removePartFile();
            if (!stopRequested_) {
                LogError("Updater", "WinHttpReadData(download) failed: " + Logger::FormatWin32Error(err));
                reportDownloadFailure(FormatWinHttpFailureMessage(err, true));
            }
            return;
        }
        if (readBytes == 0) {
            break;
        }
        if (downloaded + readBytes > kMaxInstallerBytes) {
            outFile.Reset();
            removePartFile();
            LogError("Updater", "Installer stream exceeded 128 MB safety limit.");
            reportDownloadFailure(L"下载更新失败：安装包体积超出限制");
            return;
        }

        DWORD writtenBytes = 0;
        if (!::WriteFile(outFile.Get(), chunk.data(), readBytes, &writtenBytes, nullptr) ||
            writtenBytes != readBytes) {
            const DWORD err = ::GetLastError();
            outFile.Reset();
            removePartFile();
            LogError("Updater", "WriteFile(.part) failed: " + Logger::FormatWin32Error(err));
            reportDownloadFailure(L"下载更新失败：写入磁盘失败，请检查剩余空间");
            return;
        }

        if (!hasher.Update(chunk.data(), readBytes, hashErr)) {
            outFile.Reset();
            removePartFile();
            LogError("Updater", "CNG SHA-256 streaming hash failed: " + hashErr);
            reportDownloadFailure(L"下载更新失败：SHA-256 计算异常");
            return;
        }

        downloaded += readBytes;
        const auto now = std::chrono::steady_clock::now();
        const int pct = (effectiveTotal > 0)
            ? static_cast<int>(std::min<std::uint64_t>(100u, (downloaded * 100u) / effectiveTotal))
            : -1;
        const bool timeDue = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastUiNotify).count() >= 150;
        const bool pctStep = (pct >= 0 && pct != lastNotifiedPct && (pct - lastNotifiedPct >= 2 || pct == 100));
        if (timeDue || pctStep) {
            lastUiNotify = now;
            lastNotifiedPct = pct;
            std::lock_guard<std::mutex> lock(stateMutex_);
            status_.phase = UpdatePhase::Downloading;
            status_.downloadedBytes = downloaded;
            status_.totalBytes = effectiveTotal;
            NotifyHostWindow();
        }
    }

    if (stopRequested_) {
        outFile.Reset();
        removePartFile();
        return;
    }

    if (!::FlushFileBuffers(outFile.Get())) {
        LogWarn("Updater", "FlushFileBuffers(.part) returned FALSE: " + Logger::FormatWin32Error(::GetLastError()));
    }
    outFile.Reset();

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        status_.phase = UpdatePhase::Verifying;
        status_.downloadedBytes = downloaded;
        status_.totalBytes = std::max(effectiveTotal, downloaded);
        NotifyHostWindow();
    }

    std::string computedHex;
    if (!hasher.FinalizeHex(computedHex, hashErr)) {
        removePartFile();
        LogError("Updater", "CNG SHA-256 finalization failed: " + hashErr);
        reportDownloadFailure(L"安装包完整性校验异常，已终止更新");
        return;
    }

    if (computedHex != release.expectedSha256Hex) {
        removePartFile();
        LogError(
            "Updater",
            "SHA-256 MISMATCH for " + release.assetName + " — expected=" + release.expectedSha256Hex +
                ", actual=" + computedHex + "; deleted untrusted .part file."
        );
        reportDownloadFailure(L"安装包 SHA-256 校验失败，已自动删除并终止安装");
        return;
    }

    if (!::MoveFileExW(
            partPath.c_str(),
            finalPath.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = ::GetLastError();
        removePartFile();
        LogError(
            "Updater",
            "MoveFileExW(.part -> .exe) failed: " + Logger::FormatWin32Error(err)
        );
        reportDownloadFailure(L"下载更新失败：无法保存校验后的安装包");
        return;
    }

    LogInfo(
        "Updater",
        "Downloaded and verified installer " + release.tagName + " (" + std::to_string(downloaded) +
            " bytes, sha256=" + computedHex + ") -> '" + Logger::WideToUtf8(finalPath.wstring()) + "'."
    );

    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        verifiedInstallerPath_ = finalPath;
        status_.phase = UpdatePhase::ReadyToInstall;
        status_.autoLaunchPending = true;
        status_.downloadedBytes = downloaded;
        status_.totalBytes = std::max(effectiveTotal, downloaded);
        status_.detailMessage = L"新版本 " + Logger::Utf8ToWide(release.tagName) + L" 已完成 SHA-256 校验，正在拉起安装…";
        status_.errorMessage.clear();
        NotifyHostWindow();
    }
}

void Updater::NotifyHostWindow() const noexcept {
    if (hostHwnd_ != nullptr && statusMsg_ != 0) {
        ::PostMessageW(hostHwnd_, statusMsg_, 0, 0);
    }
}

} // namespace tintide
