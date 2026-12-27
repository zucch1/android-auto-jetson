// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/channels/SensorSink.hpp>
#include <aa/protocol/Messages.hpp>
#include <aa/protocol/Sensors.hpp>

namespace aa::channels {

core::Result<void> SensorSink::on_message(const protocol::MessageView& message) {
    if (message.header.channel != protocol::ChannelRole::sensors) {
        return Error{ErrorCode::protocol_unsupported_channel};
    }
    if (message.payload.size() >= 2 &&
        (message.payload[0] != std::byte{0x80} || message.payload[1] != std::byte{0x01})) {
        ++unhandled_;
        return {};
    }
    const auto request = protocol::decode_sensor_request(message.payload);
    if (!request) { return request.error(); }
    if (request.value().type == static_cast<std::int32_t>(protocol::SensorKind::location)) {
        const bool accepted = location_offered_.value_or(false);
        auto reply = protocol::encode_sensor_response(accepted);
        if (!reply) return reply.error();
        if (auto sent = send_(std::move(reply).value()); !sent) return sent.error();
        if (accepted) location_period_ = request.value().min_update_period_ms;
        return {};
    }
    if (driving_status_offered_ &&
        request.value().type == static_cast<std::int32_t>(protocol::SensorKind::driving_status)) {
        auto reply = protocol::encode_sensor_response(true);
        if (!reply) return reply.error();
        if (auto sent = send_(std::move(reply).value()); !sent) return sent.error();
        auto batch = protocol::encode_unrestricted_driving_status_batch();
        if (!batch) return batch.error();
        return send_(std::move(batch).value());
    }
    // Remaining non-night types have no provider.
    const auto channel = request.value().type == static_cast<std::int32_t>(protocol::SensorKind::night_mode)
        ? input::SensorChannel::night_mode : input::SensorChannel::location;
    const auto response = service_.submit_request({channel, request.value().min_update_period_ms});
    const bool accepted = response.status == input::SensorRequestStatus::accepted;
    auto payload = protocol::encode_sensor_response(accepted);
    if (!payload) { return payload.error(); }
    if (auto sent = send_(std::move(payload).value()); !sent) { return sent.error(); }
    if (!accepted) { return {}; }
    auto batch = protocol::encode_night_mode_batch(service_.night_mode());
    if (!batch) { return batch.error(); }
    if (auto sent = send_(std::move(batch).value()); !sent) { return sent.error(); }
    night_mode_requested_ = true;
    return {};
}

core::Result<bool> SensorSink::poll_location(const std::optional<core::Location>& fix, std::int64_t now) {
    if (!location_period_ || !fix || !fix->valid(now) || fix->monotonic_ms <= last_fix_ ||
        (last_send_ && static_cast<std::uint64_t>(now - last_send_) < *location_period_)) return false;
    auto wire_fix = *fix;
    // Reported speed makes Android Auto pause scrolling (#431). Leave it out: a zero would be false.
    if (!driving_limits_) wire_fix.speed_mm_s.reset();
    auto batch = protocol::encode_location_batch(wire_fix);
    if (!batch) return batch.error();
    last_fix_ = fix->monotonic_ms;
    if (auto sent = send_(std::move(batch).value()); !sent) return sent.error();
    const bool first = last_send_ == 0;
    last_send_ = now;
    return first;
}

void SensorSink::on_sensor_event(const input::SensorEvent& event) {
    if (event.channel != input::SensorChannel::night_mode
        || event.origin != input::SensorOrigin::manual || (event.value != 0 && event.value != 1)) {
        event_error_ = Error{ErrorCode::channel_unsupported_capability};
        return;
    }
    auto payload = protocol::encode_night_mode_batch(event.value == 1);
    if (!payload) { event_error_ = payload.error(); return; }
    if (auto sent = send_(std::move(payload).value()); !sent) { event_error_ = sent.error(); }
}

core::Result<bool> SensorSink::set_night_mode(bool night) {
    if (!night_mode_requested_) {
        service_.preset_night_mode(night);
        return false;
    }
    event_error_.reset();
    service_.set_night_mode(night);
    if (event_error_) { return *event_error_; }
    return true;
}

void SensorSink::on_channel_close() noexcept {
    night_mode_requested_ = false;
    location_period_.reset();
    last_fix_ = last_send_ = 0;
}

} // namespace aa::channels
