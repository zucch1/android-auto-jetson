// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <unistd.h>

namespace aa::core {

[[nodiscard]] inline int fsync_interruptible(int fd) {
    int status;
    do {
        status = ::fsync(fd);
    } while (status < 0 && errno == EINTR);
    return status;
}

// Use with O_CREAT|O_EXCL so a collision cannot redirect a write.
[[nodiscard]] inline std::string random_temp_name(std::string_view prefix) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device device;
    std::string name{prefix};
    for (int draw = 0; draw < 4; ++draw) {
        const auto value = static_cast<std::uint32_t>(device()) & 0xFFFFU;
        for (int shift = 12; shift >= 0; shift -= 4) {
            name.push_back(kHex[(value >> static_cast<unsigned>(shift)) & 0xFU]);
        }
    }
    return name;
}

} // namespace aa::core
