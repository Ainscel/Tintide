#pragma once

#include "core/raii.hpp"

#include <cstdint>
#include <functional>
#include <memory>

namespace tintide::tap {

// Watches a duplicated host process handle (SYNCHRONIZE) on a background thread.
// If Tintide.exe exits, crashes, or is hard-killed via Task Manager, invokes
// onHostExited(triggerQpc) within milliseconds so the UI thread restores the native taskbar.
class Watchdog {
public:
    using ExitCallback = std::function<void(std::int64_t triggerQpc)>;

    Watchdog() = default;
    ~Watchdog();

    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    bool Start(UniqueHandle hostProcessHandle, ExitCallback onHostExited);
    void Stop();

private:
    struct SharedState;
    std::shared_ptr<SharedState> state_;
};

} // namespace tintide::tap
