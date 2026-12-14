// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Location.hpp>
#include <aa/ipc/ControlBusClient.hpp>

namespace aa::display::testcontrol {

// Synthetic GNSS for the #272 bench only. Never use for normal projection.
inline core::Result<void> push_fixed_location(ipc::ControlBusClient& client) {
    return client.push_location({
        {"monotonic_ms", std::to_string(core::Location::now_ms())},
        {"latitude_e7", "400000000"}, {"longitude_e7", "-750000000"},
        {"accuracy_mm", "5000"}, {"speed_mm_s", "0"}});
}

inline core::Result<void> start_fixed_location(ipc::ControlBusClient& client) {
    if (auto enabled = client.set_location_provider(true); !enabled) return enabled.error();
    return push_fixed_location(client);
}

} // namespace aa::display::testcontrol
