// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/input/SensorService.hpp>
#include <aa/protocol/Protocol.hpp>

#include <functional>
#include <optional>
#include <vector>

namespace aa::channels {

// Session-thread-only. The send callback uses the owning session's encrypted
// channel send path; the policy service is the sole authority for manual state.
class SensorSink final : public protocol::MessageSink, private input::SensorChannelTarget {
public:
    using Send = std::function<core::Result<void>(std::vector<std::byte>)>;
    SensorSink(input::CapabilityDescriptor descriptor, Send send)
        : send_(std::move(send)), service_(std::move(descriptor), *this) {}

    [[nodiscard]] core::Result<void> on_message(const protocol::MessageView& message) override;
    // Live day/night (#221). Once the phone has requested night mode on this
    // link, sends one night-mode batch (true). Before that request - before
    // the sensor channel is open, or after link_reset() - it only stores the
    // value, which then answers the request (false); nothing is sent. A send
    // error leaves the value stored.
    [[nodiscard]] core::Result<bool> set_night_mode(bool night);
    // Stores the value without sending: the first batch after the phone's
    // next night-mode request carries it (session start).
    void preset_night_mode(bool night) noexcept { service_.preset_night_mode(night); }
    [[nodiscard]] bool night_mode() const noexcept { return service_.night_mode(); }
    // A new link or session: the phone must request night mode again before
    // any live batch is sent. The stored value is kept.
    void link_reset() noexcept { night_mode_requested_ = false; }
    [[nodiscard]] bool night_mode_requested() const noexcept { return night_mode_requested_; }
    [[nodiscard]] std::uint64_t unhandled() const noexcept { return unhandled_; }

private:
    void on_sensor_event(const input::SensorEvent& event) override;
    Send send_;
    input::SensorService service_;
    std::optional<Error> event_error_;
    std::uint64_t unhandled_{0};
    bool night_mode_requested_{false};
};

} // namespace aa::channels
