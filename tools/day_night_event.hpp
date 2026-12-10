// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Error.hpp>
#include <aa/core/Result.hpp>

#include <chrono>
#include <cstdint>
#include <string>

namespace aa::tools {

// The `day_night` log events of both receivers (#221, INTEGRATION-CONTRACT
// "Day/night"): session_start when a session begins with a mode, then one
// line per change: forwarded (supervisor to its wired worker), sent (a
// night-mode batch went to the phone) or stored (the phone has not requested
// night mode on this link yet, or the send failed - then with `error`).
// mono_ns is CLOCK_MONOTONIC.
[[nodiscard]] inline std::int64_t day_night_mono_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

[[nodiscard]] inline std::string day_night_session_start_json(bool night) {
    return std::string{"{\"event\":\"day_night\",\"mode\":\""} + (night ? "night" : "day") +
           "\",\"outcome\":\"session_start\",\"mono_ns\":" + std::to_string(day_night_mono_ns()) + "}";
}

// The supervisor handed a change to its wired worker (which then logs sent or stored).
[[nodiscard]] inline std::string day_night_forwarded_json(bool night) {
    return std::string{"{\"event\":\"day_night\",\"mode\":\""} + (night ? "night" : "day") +
           "\",\"outcome\":\"forwarded\",\"mono_ns\":" + std::to_string(day_night_mono_ns()) + "}";
}

[[nodiscard]] inline std::string day_night_event_json(bool night, const core::Result<bool>& applied) {
    std::string line = std::string{"{\"event\":\"day_night\",\"mode\":\""} + (night ? "night" : "day") +
                       "\",\"outcome\":\"" + (applied && applied.value() ? "sent" : "stored") + "\"";
    if (!applied) { line += ",\"error\":\"" + std::string{to_string(applied.error().code())} + "\""; }
    return line + ",\"mono_ns\":" + std::to_string(day_night_mono_ns()) + "}";
}

} // namespace aa::tools
