// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How soon the zero-copy path's window takes up a new picture (#85). Qt holds
// each window update request for 5 ms by default. The presenter keeps one
// pending picture, latest wins, and the held decoder returns pictures in pairs
// that the 5 ms pump offers one tick apart, so the first of a pair was replaced
// before any render pass took it: 332 pictures in a 300 s live run, below the
// painted-rate floor. With no idle time the pass starts on the next event-loop
// turn. Updates are only requested when something changes, so nothing spins.

#include <QtGlobal>

namespace aa::display::pickup {

inline constexpr char kIdleTimeVariable[] = "QT_QPA_UPDATE_IDLE_TIME";
inline constexpr int kQtDefaultIdleMs = 5;

// Call before the first window update: Qt reads the variable once. A value the
// operator set stays.
inline void configure_zero_copy() {
    if (!qEnvironmentVariableIsSet(kIdleTimeVariable)) {
        qputenv(kIdleTimeVariable, "0");
    }
}

// The idle time Qt will apply.
inline int idle_ms() {
    bool set = false;
    const int value = qEnvironmentVariableIntValue(kIdleTimeVariable, &set);
    return set ? value : kQtDefaultIdleMs;
}

}  // namespace aa::display::pickup
