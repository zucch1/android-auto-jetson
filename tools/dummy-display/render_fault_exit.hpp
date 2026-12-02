// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/display/TelemetryWriter.hpp>

#include <atomic>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace aa::display {

inline constexpr int kRestartRequiredExit = 1;

// Set once teardown has proved Qt and GL are not wedged (the upload renderer
// was stopped), so the fallback below must not cut a healthy shutdown short.
inline std::atomic<bool> render_fault_exit_cancelled{false};

inline void cancel_render_fault_exit() noexcept { render_fault_exit_cancelled.store(true); }

template<class RequestQuit>
void exit_on_render_fault(TelemetryWriter& telemetry, std::string_view code, std::string_view cause,
                         RequestQuit request_quit) {
    using namespace std::chrono_literals;
    // Arm the fallback before enqueue or drain can block on the writer mutex.
    std::thread([] {
        std::this_thread::sleep_for(750ms);
        if (!render_fault_exit_cancelled.load()) { _exit(kRestartRequiredExit); }
    }).detach();
    static_cast<void>(telemetry.enqueue(
        "{\"event\":\"display_error\",\"stage\":\"render\",\"code\":\"" + std::string(code) +
        "\",\"cause\":\"" + std::string(cause) + "\"}"));
    static_cast<void>(telemetry.drain(150ms));
    request_quit();
}

} // namespace aa::display
