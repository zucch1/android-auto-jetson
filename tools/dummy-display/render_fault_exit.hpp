// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/display/TelemetryWriter.hpp>

#include <chrono>
#include <thread>
#include <unistd.h>

namespace aa::display {

inline constexpr int kRestartRequiredExit = 1;

template<class RequestQuit>
void exit_on_render_fault(TelemetryWriter& telemetry, RequestQuit request_quit) {
    using namespace std::chrono_literals;
    // The render watchdog can report while Qt is blocked in a basic render
    // loop. Give the writer bounded time to publish the fault before arming
    // a fallback that does not depend on Qt or on application object lifetime.
    static_cast<void>(telemetry.drain(150ms));
    std::thread([] {
        std::this_thread::sleep_for(750ms);
        _exit(kRestartRequiredExit);
    }).detach();
    request_quit();
}

} // namespace aa::display
