// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <time.h>
#include <cstdint>
#include <optional>

namespace aa::core {

// Sensitive. Never format for diagnostics, persist or expose through status.
struct Location final {
    std::int64_t monotonic_ms{};
    std::int32_t latitude_e7{};
    std::int32_t longitude_e7{};
    std::uint32_t accuracy_mm{};
    std::optional<std::int32_t> speed_mm_s{};
    std::optional<std::int32_t> bearing_e6{};
    std::optional<std::int32_t> altitude_cm{};

    static std::int64_t now_ms() noexcept {
        // Count suspend time too, so a pre-sleep fix cannot survive wake.
        timespec now{};
        if (::clock_gettime(CLOCK_BOOTTIME, &now) != 0) return 0;
        return now.tv_sec * 1000 + now.tv_nsec / 1000000;
    }
    [[nodiscard]] bool valid(std::int64_t now) const noexcept {
        return monotonic_ms > 0 && now >= monotonic_ms && now - monotonic_ms < 5000 &&
               latitude_e7 >= -900000000 && latitude_e7 <= 900000000 &&
               longitude_e7 >= -1800000000 && longitude_e7 <= 1800000000 &&
               accuracy_mm > 0 && speed_mm_s.value_or(0) >= 0 &&
               bearing_e6.value_or(0) >= 0 && bearing_e6.value_or(0) < 360000000;
    }
};

} // namespace aa::core
