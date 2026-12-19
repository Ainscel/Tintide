#include "tap/watchdog.hpp"

#include "tap/tap_logger.hpp"

#include <Windows.h>

#include <atomic>
#include <thread>
#include <utility>

namespace tintide::tap {

struct Watchdog::SharedState {
    UniqueHandle stopEvent;
    UniqueHandle hostProcess;
    std::atomic<bool> stopped{false};
};

Watchdog::~Watchdog() {
    Stop();
}

bool Watchdog::Start(UniqueHandle hostProcessHandle, ExitCallback onHostExited) {
    Stop();

    if (!hostProcessHandle || !onHostExited) {
        TapLogger::Instance().Warn("Watchdog::Start called with invalid handle or empty callback.");
        return false;
    }

    auto state = std::make_shared<SharedState>();
    state->stopEvent.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!state->stopEvent) {
        TapLogger::Instance().Error("Watchdog::Start CreateEventW failed.");
        return false;
    }
    state->hostProcess = std::move(hostProcessHandle);
    state_ = state;

    TapLogger::Instance().Info("Watchdog armed on host process handle.");

    std::thread([state, callback = std::move(onHostExited)]() {
        HANDLE waitHandles[2] = {state->stopEvent.Get(), state->hostProcess.Get()};
        const DWORD waitRes = ::WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
        if (waitRes == WAIT_OBJECT_0 + 1 && !state->stopped.load()) {
            LARGE_INTEGER qpc{};
            ::QueryPerformanceCounter(&qpc);
            TapLogger::Instance().Warn("Watchdog detected host process termination; dispatching recovery.");
            callback(qpc.QuadPart);
        } else if (waitRes == WAIT_OBJECT_0) {
            TapLogger::Instance().Info("Watchdog stopped cleanly via stopEvent.");
        } else {
            TapLogger::Instance().Warn("Watchdog WaitForMultipleObjects returned unexpected code.");
        }
    }).detach();

    return true;
}

void Watchdog::Stop() {
    if (state_) {
        state_->stopped.store(true);
        if (state_->stopEvent) {
            ::SetEvent(state_->stopEvent.Get());
        }
        state_.reset();
    }
}

} // namespace tintide::tap
