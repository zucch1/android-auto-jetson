// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Location.hpp>
#include <aa/ipc/ControlBusClient.hpp>

#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace aa::display::testcontrol {

using LocationFields = std::map<std::string, std::string>;

inline core::Result<void> push_location(ipc::ControlBusClient& client, const LocationFields& fix) {
    return client.push_location(fix);
}

// Synthetic GNSS for the #272 and #431 benches only. Never use for normal
// projection. Still by default; the moving modes go north at 15 m/s (54 km/h).
// Movement and the reported speed vary separately, to tell which one matters.
class TestLocation final {
public:
    struct Mode {
        bool moving{false};
        std::optional<int> speed_mm_s{0};
    };

    static std::optional<Mode> parse(std::string_view text) {
        if (text == "still") return Mode{false, 0};
        if (text == "speed") return Mode{true, 15000};
        if (text == "no-speed") return Mode{true, std::nullopt};
        if (text == "zero-speed") return Mode{true, 0};
        if (text == "still-speed") return Mode{false, 15000};
        if (text == "still-no-speed") return Mode{false, std::nullopt};
        return std::nullopt;
    }
    void set(Mode mode) noexcept { mode_ = mode; }

    LocationFields next(std::int64_t now = core::Location::now_ms()) {
        if (mode_.moving && last_ms_ > 0) moved_ms_ += now - last_ms_;
        last_ms_ = now;
        // 15 m of latitude is about 1347 e-7 degrees.
        LocationFields fix{{"monotonic_ms", std::to_string(now)},
                           {"latitude_e7", std::to_string(400000000 + moved_ms_ * 1347 / 1000)},
                           {"longitude_e7", "-750000000"},
                           {"accuracy_mm", "5000"}};
        if (mode_.speed_mm_s) fix["speed_mm_s"] = std::to_string(*mode_.speed_mm_s);
        if (mode_.moving) fix["bearing_e6"] = "0";
        return fix;
    }

    core::Result<void> start(ipc::ControlBusClient& client) {
        if (auto enabled = client.set_location_provider(true); !enabled) return enabled.error();
        return push_location(client, next());
    }

private:
    Mode mode_{};
    std::int64_t last_ms_{};
    std::int64_t moved_ms_{};
};

} // namespace aa::display::testcontrol
