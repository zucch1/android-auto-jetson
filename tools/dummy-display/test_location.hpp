// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Location.hpp>
#include <aa/ipc/ControlBusClient.hpp>

#include <cstdint>
#include <map>
#include <string>

namespace aa::display::testcontrol {

// Synthetic GNSS for the bench only (#272, #431). Never use for normal projection.
// The moving position drives north at 15 m/s (54 km/h) and reports that speed.
struct TestLocation final {
    static constexpr std::int64_t kSpeedMmS = 15'000;
    bool moving{false};
    std::int64_t started_ms{};

    [[nodiscard]] std::map<std::string, std::string> next(std::int64_t now_ms) {
        if (started_ms == 0) started_ms = now_ms;
        // One metre north is about 89.8 units of 1e-7 degrees.
        const auto north = moving ? (now_ms - started_ms) * kSpeedMmS / 1000 * 898 / 10'000 : 0;
        std::map<std::string, std::string> fix{
            {"monotonic_ms", std::to_string(now_ms)},
            {"latitude_e7", std::to_string(400'000'000 + north)}, {"longitude_e7", "-750000000"},
            {"accuracy_mm", "5000"}, {"speed_mm_s", moving ? std::to_string(kSpeedMmS) : "0"}};
        if (moving) fix.emplace("bearing_e6", "0");
        return fix;
    }
    [[nodiscard]] core::Result<void> push(ipc::ControlBusClient& client) {
        return client.push_location(next(core::Location::now_ms()));
    }
    [[nodiscard]] core::Result<void> start(ipc::ControlBusClient& client) {
        if (auto enabled = client.set_location_provider(true); !enabled) return enabled.error();
        return push(client);
    }
};

} // namespace aa::display::testcontrol
