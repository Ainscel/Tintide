#pragma once

#include <guiddef.h>

#include <cstdint>

namespace tintide::tap {

// Fixed CLSID for Tintide.TaskbarTap.dll COM activation via InitializeXamlDiagnosticsEx.
// {9E72A4D1-6B3C-4F18-9A42-5C31E8D7B204}
inline constexpr CLSID kTintideTapClsid = {
    0x9e72a4d1,
    0x6b3c,
    0x4f18,
    {0x9a, 0x42, 0x5c, 0x31, 0xe8, 0xd7, 0xb2, 0x04}
};

inline constexpr wchar_t kTapDllFileName[] = L"Tintide.TaskbarTap.dll";
inline constexpr wchar_t kTapLogFileName[] = L"tintide_tap.log";
inline constexpr wchar_t kProbeInitPrefix[] = L"probe";
inline constexpr wchar_t kProbeRescanInitPrefix[] = L"probe-rescan";
inline constexpr wchar_t kServeInitPrefix[] = L"serve:";
inline constexpr wchar_t kLegacyTapServerPipePrefix[] = L"\\\\.\\pipe\\TintideTapServer_";
inline constexpr wchar_t kTapServerPipePrefix[] = L"\\\\.\\pipe\\TintideTapServerV2_";

inline constexpr std::uint32_t kTapMessageMagic = 0x54494E54u; // 'TINT'

enum class TapCommand : std::uint32_t {
    Hello = 1,
    MountSurface = 2,
    SetVisible = 3,
    Detach = 4,        // Restores all native taskbars; TAP stays dormant for instant reconnect
    ShutdownTap = 5,   // Restores all native taskbars & stops dormant TAP server (DLL upgrade)
    SyncSize = 6,      // Verifies target slot health & syncs SpriteVisual logical size on UI thread
    SetTrayShadow = 7, // Enables/disables contour-hugging DropShadow behind SystemTray text & icons
    UnmountSurface = 8,// Restores & unmounts a single target taskbar slot without detaching others
    RescanSlots = 9    // Performs same-UI-thread incremental Advise/Unadvise scan to discover new slots
};

enum class TapStatus : std::uint32_t {
    Ok = 0,
    HashMismatch = 1,
    NotReady = 2,
    Failed = 3
};

// Legacy v1 48-byte message layout retained solely for graceful ShutdownTap upgrade of older dormant TAPs.
struct LegacyTapMessageV1 {
    std::uint32_t magic = kTapMessageMagic;
    TapCommand command = TapCommand::ShutdownTap;
    std::uint64_t surfaceHandleValue = 0;
    std::uint64_t hostProcessHandleValue = 0;
    std::uint64_t dllHash = 0;
    float logicalWidth = 0.0f;
    float logicalHeight = 0.0f;
    std::uint32_t visible = 1;
    std::uint32_t reserved = 0;
};

struct TapMessage {
    std::uint32_t magic = kTapMessageMagic;
    TapCommand command = TapCommand::Hello;
    std::uint64_t targetTaskbarHwnd = 0;      // 0 = broadcast (SetVisible/SetTrayShadow/Detach); non-zero = specific Shell_*TrayWnd
    std::uint64_t surfaceHandleValue = 0;     // MountSurface: duplicated DComp surface handle
    std::uint64_t hostProcessHandleValue = 0; // MountSurface: optional duplicated host process handle (SYNCHRONIZE)
    std::uint64_t dllHash = 0;                // Hello: FNV-1a 64-bit hash of host's Tintide.TaskbarTap.dll
    float logicalWidth = 0.0f;
    float logicalHeight = 0.0f;
    std::uint32_t visible = 1;                // MountSurface / SetVisible: visible; SetTrayShadow: enabled (0/1)
    std::uint32_t reserved = 0;               // SetTrayShadow: lightTheme (0=dark/white text, 1=light/dark text)
};

struct TapReply {
    std::uint32_t magic = kTapMessageMagic;
    TapStatus status = TapStatus::Ok;
    std::uint64_t dllHash = 0;
};

static_assert(sizeof(LegacyTapMessageV1) == 48, "LegacyTapMessageV1 layout must stay 48 bytes");
static_assert(sizeof(TapMessage) == 56, "TapMessage binary layout must remain fixed across processes");
static_assert(sizeof(TapReply) == 16, "TapReply binary layout must remain fixed across processes");

} // namespace tintide::tap
