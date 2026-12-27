// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/input/SensorService.hpp>
#include <aa/core/Location.hpp>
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
    // Ends active subscriptions when the phone closes the sensor channel on
    // the current link, while keeping the saved manual day/night choice and
    // this link's location and driving status offers so reopening and re-subscribing works.
    void on_channel_close() noexcept override;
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
    // A new link must request each sensor again. Keep the manual theme,
    // but re-evaluate GNSS availability on the next discovery.
    void link_reset() noexcept {
        on_channel_close();
        driving_status_offered_ = false;
        location_offered_.reset();
    }
    // The phone's own driving limits (#431), off by default. Off: driving
    // status is offered and always answers "unrestricted", and a fix loses its
    // speed. On: driving status is not offered and the client's speed is sent.
    // Set before the link's service discovery.
    void set_driving_limits(bool on) noexcept { driving_limits_ = on; }
    // Service discovery asks once it has a touchscreen to list with driving
    // status. A request for driving status is only accepted after a yes.
    [[nodiscard]] bool offer_driving_status() noexcept { return driving_status_offered_ = !driving_limits_; }
    [[nodiscard]] bool offer_location(bool available) noexcept {
        if (!location_offered_) location_offered_ = available;
        return *location_offered_;
    }
    [[nodiscard]] bool location_requested() const noexcept { return location_period_.has_value(); }
    // True only on the first successful fix for this link, for bench verification.
    [[nodiscard]] core::Result<bool> poll_location(const std::optional<core::Location>& fix,
                                                  std::int64_t now = core::Location::now_ms());
    [[nodiscard]] bool night_mode_requested() const noexcept { return night_mode_requested_; }
    [[nodiscard]] std::uint64_t unhandled() const noexcept { return unhandled_; }

private:
    void on_sensor_event(const input::SensorEvent& event) override;
    Send send_;
    input::SensorService service_;
    std::optional<Error> event_error_;
    std::uint64_t unhandled_{0};
    bool driving_limits_{false};
    bool driving_status_offered_{false};
    std::optional<bool> location_offered_;
    std::optional<std::uint64_t> location_period_;
    std::int64_t last_fix_{};
    std::int64_t last_send_{};
    bool night_mode_requested_{false};
};

} // namespace aa::channels
