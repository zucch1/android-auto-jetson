// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How soon the zero-copy path's window takes up a new picture (#85). Qt holds
// each window update request before the pass (5 ms by default on the measured
// Qt 6.4; it differs between versions and screens). The presenter keeps one
// pending picture, latest wins, and when two pictures leave the decoder close
// together the 5 ms pump offers them one tick apart, so the first was replaced
// before any render pass took it (docs/gpu-video.md, "Presenter pickup"). With
// no idle time the pass starts on the next event-loop turn. Updates are only
// requested when something changes, so nothing spins.

#include <QtGlobal>

#include <optional>

namespace aa::display::pickup {

inline constexpr char kIdleTimeVariable[] = "QT_QPA_UPDATE_IDLE_TIME";

// Call before the first window update: Qt reads the variable once. A value the
// operator set stays.
inline void configure_zero_copy() {
    if (!qEnvironmentVariableIsSet(kIdleTimeVariable)) {
        qputenv(kIdleTimeVariable, "0");
    }
}

// The configured override. Empty when the variable holds no number: Qt then
// picks its own idle time.
inline std::optional<int> configured_idle_ms() {
    bool numeric = false;
    const int value = qEnvironmentVariableIntValue(kIdleTimeVariable, &numeric);
    return numeric ? std::optional<int>{value} : std::nullopt;
}

}  // namespace aa::display::pickup
