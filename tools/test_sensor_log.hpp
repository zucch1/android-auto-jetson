// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// #431 bench only (--test-only-sensor-log): which sensors the phone asked for
// and what was sent. Never logs a position.

#include <aa/protocol/Protocol.hpp>
#include <aa/protocol/Sensors.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace aa::tools {

namespace detail {
// The value of varint field `wanted` in a flat protobuf message made of
// varints only, as DrivingStatusData, NightModeData and LocationData are.
inline std::optional<std::uint64_t> varint_field(std::span<const std::byte> body, std::uint64_t wanted) {
    std::size_t at = 0;
    const auto varint = [&]() -> std::optional<std::uint64_t> {
        std::uint64_t value = 0;
        for (int shift = 0; shift < 64 && at < body.size(); shift += 7) {
            const auto byte = std::to_integer<std::uint64_t>(body[at++]);
            value |= (byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) return value;
        }
        return std::nullopt;
    };
    while (at < body.size()) {
        const auto key = varint();
        if (!key || (*key & 7) != 0) return std::nullopt;
        const auto value = varint();
        if (!value) return std::nullopt;
        if (*key >> 3 == wanted) return value;
    }
    return std::nullopt;
}
} // namespace detail

// One line for a payload this receiver sends on the sensor channel.
inline std::string test_sensor_sent_json(std::span<const std::byte> payload) {
    if (payload.size() < 4 || payload[0] != std::byte{0x80}) return {};
    if (payload[1] == std::byte{0x02}) {
        return std::string{"{\"event\":\"test_sensor_response\",\"accepted\":"} +
               (detail::varint_field(payload.subspan(2), 1) == 0U ? "true}" : "false}");
    }
    if (payload[1] != std::byte{0x03}) return {};
    // A batch here has one entry shorter than 128 bytes; its field number is the sensor type.
    const auto type = std::to_integer<unsigned>(payload[2]) >> 3;
    const auto body = payload.subspan(4);
    std::string line = "{\"event\":\"test_sensor_batch\",\"type\":" + std::to_string(type);
    if (type == 13) {
        const auto status = detail::varint_field(body, 1);
        line += ",\"status\":" + (status ? std::to_string(*status) : std::string{"null"});
    } else if (type == 1) {
        const auto speed = detail::varint_field(body, 6);
        line += ",\"speed_e3\":" + (speed ? std::to_string(*speed) : std::string{"null"});
    }
    return line + "}";
}

class TestSensorLog final : public protocol::MessageSink {
public:
    using Log = std::function<void(const std::string&)>;
    TestSensorLog(protocol::MessageSink& next, Log log) : next_(next), log_(std::move(log)) {}

    [[nodiscard]] core::Result<void> on_message(const protocol::MessageView& message) override {
        if (const auto request = protocol::decode_sensor_request(message.payload)) {
            log_("{\"event\":\"test_sensor_request\",\"type\":" + std::to_string(request.value().type) +
                 ",\"period_ms\":" + std::to_string(request.value().min_update_period_ms) + "}");
        }
        return next_.on_message(message);
    }

private:
    protocol::MessageSink& next_;
    Log log_;
};

} // namespace aa::tools
