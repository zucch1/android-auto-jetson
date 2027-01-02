// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/ControlDispatcher.hpp>

#include <aa/ipc/Contract.hpp>
#include <aa/ipc/dbus_contract.generated.hpp>

#include "BusWire.hpp"
#include "DispatchReply.hpp"
#include "PropertiesDispatch.hpp"

#include <cstddef>
#include <map>
#include <string>

namespace aa::ipc {

namespace {

constexpr std::string_view kIntrospectableInterface = "org.freedesktop.DBus.Introspectable";
constexpr std::string_view kPropertiesInterface = "org.freedesktop.DBus.Properties";

[[nodiscard]] std::string_view error_name_for(ErrorCode code) {
    switch (code) {
    case ErrorCode::ipc_peer_unauthorized: return kPeerUnauthorizedError;
    case ErrorCode::ipc_consumer_rejected: return kConsumerRejectedError;
    case ErrorCode::ipc_malformed_request: return kMalformedRequestError;
    case ErrorCode::ipc_queue_full: return kQueueFullError;
    case ErrorCode::ipc_stale_incarnation: return kStaleIncarnationError;
    case ErrorCode::ipc_stale_state: return kStaleStateError;
    case ErrorCode::session_illegal_transition: return kIllegalTransitionError;
    case ErrorCode::trust_approval_pending: return kApprovalPendingError;
    case ErrorCode::trust_not_wired_candidate: return kNotWiredCandidateError;
    case ErrorCode::invalid_argument: return "org.freedesktop.DBus.Error.InvalidArgs";
    default: return "org.freedesktop.DBus.Error.Failed";
    }
}

[[nodiscard]] OutboundReply from_void(const core::Result<void>& result) {
    return result.has_value() ? ok(std::monostate{})
                              : error_reply(error_name_for(result.error().code()),
                                            result.error().message());
}

// Used for writes that can commit before directory sync fails.
[[nodiscard]] OutboundReply from_durable_write(const core::Result<void>& result) {
    if (!result.has_value() && result.error().code() == ErrorCode::trust_store_not_durable) {
        return error_reply(kNotDurableError, result.error().message());
    }
    return from_void(result);
}

// Strict a{ss} argument: bounded length and entry count, no duplicate keys.
[[nodiscard]] core::Result<std::map<std::string, std::string>> read_string_map(dbus_adapter::Cursor& cursor) {
    constexpr std::size_t kMaxBytes = 4096;
    constexpr std::size_t kMaxEntries = 32;
    const auto length = cursor.read_u32();
    if (!length || length.value() > kMaxBytes || !cursor.align(8)) return Error{ErrorCode::ipc_malformed_request};
    const std::size_t end = cursor.position() + length.value();
    std::map<std::string, std::string> entries;
    while (cursor.position() < end) {
        if (entries.size() >= kMaxEntries || !cursor.align(8)) return Error{ErrorCode::ipc_malformed_request};
        auto key = cursor.read_string();
        auto value = cursor.read_string();
        if (!key || !value || cursor.position() > end ||
            !entries.emplace(std::move(key.value()), std::move(value.value())).second) {
            return Error{ErrorCode::ipc_malformed_request};
        }
    }
    if (cursor.position() != end) return Error{ErrorCode::ipc_malformed_request};
    return entries;
}

[[nodiscard]] bool is_unique_name(std::string_view name) {
    if (name.size() < 2 || name.front() != ':') {
        return false;
    }
    bool has_digit = false;
    for (const char character : name.substr(1)) {
        if (character == '.') {
            continue;
        }
        if (character < '0' || character > '9') {
            return false;
        }
        has_digit = true;
    }
    return has_digit;
}

[[nodiscard]] OutboundReply dispatch_member(ControlService& service, const BusName& sender,
                                            std::size_t index, std::span<const std::uint8_t> body) {
    dbus_adapter::Cursor cursor(body);
    switch (index) {
    case 0: {
        auto name = cursor.read_string();
        if (!name.has_value() || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto registered = service.register_consumer(sender, BusName{name.value()});
        if (!registered.has_value()) {
            return error_reply(error_name_for(registered.error().code()),
                               registered.error().message());
        }
        return ok(registered.value().value);
    }
    case 1: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.unregister_consumer(sender));
    }
    case 2: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.start_projection(sender));
    }
    case 3: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.stop_projection(sender));
    }
    case 4: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto request = service.request_add_phone(sender);
        if (!request.has_value()) {
            return error_reply(error_name_for(request.error().code()), request.error().message());
        }
        return ok(request.value().value);
    }
    case 5: {
        auto id = cursor.read_u64();
        if (!id.has_value() || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_durable_write(
            service.confirm_phone_pairing(sender, core::PairingRequestId{id.value()}));
    }
    case 6: {
        auto id = cursor.read_u64();
        if (!id.has_value() || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.cancel_phone_pairing(sender, core::PairingRequestId{id.value()}));
    }
    case 7: {
        auto id = cursor.read_u64();
        if (!id.has_value() || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.forget_phone(sender, core::PhoneId{id.value()}));
    }
    case 8: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return ok(service.state());
    }
    case 9: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return ok(service.legacy_capabilities());
    }
    case 10: {
        auto width = cursor.read_u32();
        auto height = cursor.read_u32();
        auto dpi = cursor.read_u32();
        if (!width.has_value() || !height.has_value() || !dpi.has_value() || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        if (width.value() > 65535U || height.value() > 65535U) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "viewport out of range");
        }
        const Viewport viewport{static_cast<std::uint16_t>(width.value()),
                                static_cast<std::uint16_t>(height.value()), dpi.value()};
        return from_void(service.set_display_viewport(sender, viewport));
    }
    case 11: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return ok(service.ping());
    }
    case 12: {
        const auto id = cursor.read_u64();
        if (!id || !body_consumed(cursor)) return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        const auto value = service.pairing_comparison(sender, core::PairingRequestId{id.value()});
        if (!value) return error_reply(error_name_for(value.error().code()), value.error().message());
        return ok(value.value());
    }
    case 13: {
        const auto request = cursor.read_u64(); const auto id = cursor.read_u64(); const auto accept = cursor.read_u32();
        if (!request || !id || !accept || accept.value() > 1 || !body_consumed(cursor))
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        return from_void(service.respond_pairing_comparison(sender, core::PairingRequestId{request.value()},
            {id.value(), accept.value() != 0}));
    }
    case 14: {
        const auto id = cursor.read_u64();
        if (!id || !body_consumed(cursor)) return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        const auto value = service.pairing_candidate(sender, core::PairingRequestId{id.value()});
        if (!value) return error_reply(error_name_for(value.error().code()), value.error().message());
        return ok(value.value());
    }
    case 15: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.request_idr_recovery(sender));
    }
    case 16: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto listed = service.list_phones(sender);
        if (!listed) {
            return error_reply(error_name_for(listed.error().code()), listed.error().message());
        }
        return ok(listed.value());
    }
    case 17: {
        const auto id = cursor.read_u64();
        if (!id || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto outcome = service.pairing_outcome(sender, core::PairingRequestId{id.value()});
        if (!outcome) {
            return error_reply(error_name_for(outcome.error().code()), outcome.error().message());
        }
        return ok(outcome.value());
    }
    case dbus_contract::kSetProjectionModeIndex: {
        const auto mode = cursor.read_string();
        if (!mode || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.set_projection_mode(sender, mode.value()));
    }
    case dbus_contract::kSetTransportEnabledIndex: {
        const auto transport = cursor.read_string();
        const auto enabled = cursor.read_u32();
        if (!transport || !enabled || enabled.value() > 1 || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.set_transport_enabled(sender, transport.value(), enabled.value() != 0));
    }
    case dbus_contract::kListVideoOptionsIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto options = service.video_options(sender);
        return options ? ok(options.value())
                       : error_reply(error_name_for(options.error().code()), options.error().message());
    }
    case dbus_contract::kGetVideoSettingsIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto settings = service.video_settings(sender);
        return settings ? ok(settings.value())
                        : error_reply(error_name_for(settings.error().code()), settings.error().message());
    }
    case dbus_contract::kSetVideoPathIndex:
    case dbus_contract::kSetVideoProfileIndex: {
        const auto value = cursor.read_string();
        if (!value || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_durable_write(service.set_video_choice(sender, index == dbus_contract::kSetVideoPathIndex,
                                                     value.value()));
    }
    case dbus_contract::kReportVideoPathIndex: {
        const auto projection = cursor.read_u64();
        const auto effective = cursor.read_string();
        const auto cause = cursor.read_string();
        const auto override = cursor.read_u32();
        if (!projection || !effective || !cause || !override || override.value() > 1 || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.report_video_path(sender, projection.value(), effective.value(),
                                                   cause.value(), override.value() != 0));
    }
    case dbus_contract::kReportVideoSupportIndex: {
        const auto path = cursor.read_string();
        const auto cause = cursor.read_string();
        if (!path || !cause || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.report_video_support(sender, path.value(), cause.value()));
    }
    case dbus_contract::kSetContentMarginsIndex: {
        const auto width = cursor.read_u32();
        const auto height = cursor.read_u32();
        const auto top = cursor.read_u32();
        const auto bottom = cursor.read_u32();
        const auto left = cursor.read_u32();
        const auto right = cursor.read_u32();
        if (!width || !height || !top || !bottom || !left || !right || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto outcome = service.set_content_margins(sender,
            {{width.value(), height.value()}, {top.value(), bottom.value(), left.value(), right.value()}});
        return outcome ? ok(outcome.value())
                       : error_reply(error_name_for(outcome.error().code()), outcome.error().message());
    }
    case dbus_contract::kGetContentMarginsStatusIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto status = service.content_margins_status(sender);
        return status ? ok(status.value())
                      : error_reply(error_name_for(status.error().code()), status.error().message());
    }
    case dbus_contract::kGetDisplayDescriptionIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto description = service.display_description(sender);
        return description ? ok(description.value())
                           : error_reply(error_name_for(description.error().code()), description.error().message());
    }
    case dbus_contract::kSetLocationProviderIndex: {
        const auto enabled = cursor.read_u32();
        if (!enabled || enabled.value() > 1 || !body_consumed(cursor))
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        return from_void(service.set_location_provider(sender, enabled.value() != 0));
    }
    case dbus_contract::kPushLocationIndex:
    case dbus_contract::kSetDisplayDescriptionIndex: {
        const auto fields = read_string_map(cursor);
        if (!fields || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        if (index == dbus_contract::kPushLocationIndex) return from_void(service.push_location(sender, fields.value()));
        return from_durable_write(service.set_display_description(sender, fields.value()));
    }
    case dbus_contract::kGetNavigationFocusIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto status = service.navigation_focus_status(sender);
        return status ? ok(status.value())
                      : error_reply(error_name_for(status.error().code()), status.error().message());
    }
    case dbus_contract::kSetNavigationFocusIndex: {
        const auto holder = cursor.read_string();
        if (!holder || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.set_navigation_focus(sender, holder.value()));
    }
    case dbus_contract::kGetDayNightIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto status = service.day_night_status(sender);
        return status ? ok(status.value())
                      : error_reply(error_name_for(status.error().code()), status.error().message());
    }
    case dbus_contract::kSetDayNightIndex: {
        const auto mode = cursor.read_string();
        if (!mode || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_durable_write(service.set_day_night(sender, mode.value()));
    }
    case dbus_contract::kGetExtendedCapabilitiesIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return ok(service.capabilities());
    }
    case dbus_contract::kApplySettingsNowIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto outcome = service.apply_settings_now(sender);
        return outcome ? ok(outcome.value())
                       : error_reply(error_name_for(outcome.error().code()), outcome.error().message());
    }
    case dbus_contract::kGetApplyStatusIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto status = service.apply_status(sender);
        return status ? ok(status.value())
                      : error_reply(error_name_for(status.error().code()), status.error().message());
    }
    case dbus_contract::kGetRuntimeSettingsIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto rows = service.runtime_settings(sender);
        return rows ? ok(rows.value()) : error_reply(error_name_for(rows.error().code()), rows.error().message());
    }
    case dbus_contract::kSetRuntimeSettingIndex: {
        const auto name = cursor.read_string();
        if (!name) return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        const auto value = cursor.read_string();
        if (!value || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_durable_write(service.set_runtime_setting(sender, name.value(), value.value()));
    }
    case dbus_contract::kSetScreenVisibleIndex: {
        const auto visible = cursor.read_u32();
        if (!visible || visible.value() > 1 || !body_consumed(cursor))
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        return from_void(service.set_screen_visible(sender, visible.value() != 0));
    }
    case dbus_contract::kResetRuntimeSettingIndex: {
        const auto name = cursor.read_string();
        if (!name || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_durable_write(service.reset_runtime_setting(sender, name.value()));
    }
    case dbus_contract::kStartSessionIndex: {
        const auto incarnation = cursor.read_u64();
        const auto transport = cursor.read_string();
        const auto phone = cursor.read_u64();
        if (!incarnation || !transport || !phone || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.start_session(sender, incarnation.value(), transport.value(),
                                               core::PhoneId{phone.value()}));
    }
    case dbus_contract::kListAttachedPhonesIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto listed = service.list_attached_phones(sender);
        return listed ? ok(listed.value())
                      : error_reply(error_name_for(listed.error().code()), listed.error().message());
    }
    case dbus_contract::kGetResourcesIndex: {
        if (!body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto resources = service.get_resources(sender);
        return resources ? ok(resources.value())
                         : error_reply(error_name_for(resources.error().code()),
                                       resources.error().message());
    }
    case dbus_contract::kGrantResourceIndex: {
        const auto incarnation = cursor.read_u64();
        const auto resource = cursor.read_string();
        const auto want_id = cursor.read_u64();
        const auto replaces = cursor.read_u64();
        const auto terms = read_string_map(cursor);
        if (!incarnation || !resource || !want_id || !replaces || !terms || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto granted = service.grant_resource(sender, incarnation.value(), resource.value(),
                                                    want_id.value(), replaces.value(), terms.value());
        return granted ? ok(granted.value())
                       : error_reply(error_name_for(granted.error().code()),
                                     granted.error().message());
    }
    case dbus_contract::kRefuseResourceIndex: {
        const auto incarnation = cursor.read_u64();
        const auto resource = cursor.read_string();
        const auto want_id = cursor.read_u64();
        const auto reason = cursor.read_string();
        if (!incarnation || !resource || !want_id || !reason || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.refuse_resource(sender, incarnation.value(), resource.value(),
                                                 want_id.value(), reason.value()));
    }
    case dbus_contract::kRevokeResourceIndex: {
        const auto incarnation = cursor.read_u64();
        const auto resource = cursor.read_string();
        const auto number = cursor.read_u64();
        const auto deadline_ms = cursor.read_u32();
        const auto reason = cursor.read_string();
        if (!incarnation || !resource || !number || !deadline_ms || !reason || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto status = service.revoke_resource(sender, incarnation.value(), resource.value(),
                                                    number.value(), deadline_ms.value(),
                                                    reason.value());
        return status ? ok(status.value())
                      : error_reply(error_name_for(status.error().code()),
                                    status.error().message());
    }
    case dbus_contract::kGetGrantIndex: {
        const auto incarnation = cursor.read_u64();
        const auto resource = cursor.read_string();
        const auto number = cursor.read_u64();
        if (!incarnation || !resource || !number || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto grant = service.get_grant(sender, incarnation.value(), resource.value(),
                                             number.value());
        return grant ? ok(grant.value())
                     : error_reply(error_name_for(grant.error().code()), grant.error().message());
    }
    case dbus_contract::kReleaseAllIndex: {
        const auto incarnation = cursor.read_u64();
        const auto deadline_ms = cursor.read_u32();
        const auto reason = cursor.read_string();
        if (!incarnation || !deadline_ms || !reason || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto status = service.release_all(sender, incarnation.value(), deadline_ms.value(),
                                                reason.value());
        return status ? ok(status.value())
                      : error_reply(error_name_for(status.error().code()),
                                    status.error().message());
    }
    case dbus_contract::kResumeGrantsIndex: {
        const auto incarnation = cursor.read_u64();
        const auto barrier = cursor.read_u64();
        if (!incarnation || !barrier || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.resume_grants(sender, incarnation.value(), barrier.value()));
    }
    case dbus_contract::kConfirmScreenRetiredIndex: {
        const auto incarnation = cursor.read_u64();
        const auto number = cursor.read_u64();
        const auto attachment = cursor.read_u64();
        if (!incarnation || !number || !attachment || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.confirm_screen_retired(sender, incarnation.value(), number.value(),
                                                        attachment.value()));
    }
    case dbus_contract::kOpenAudioIndex: {
        const auto incarnation = cursor.read_u64();
        const auto grant = cursor.read_u64();
        const auto session = cursor.read_u64();
        const auto version = cursor.read_u32();
        const auto max_payload = cursor.read_u32();
        if (!incarnation || !grant || !session || !version || !max_payload || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        auto opened = service.open_audio(sender, incarnation.value(), grant.value(), session.value(),
                                         version.value(), max_payload.value());
        return opened ? ok(std::move(opened.value()))
                      : error_reply(error_name_for(opened.error().code()), opened.error().message());
    }
    case dbus_contract::kConfirmAudioRetiredIndex: {
        const auto incarnation = cursor.read_u64();
        const auto grant = cursor.read_u64();
        const auto session = cursor.read_u64();
        const auto proof = cursor.read_string();
        if (!incarnation || !grant || !session || !proof || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.confirm_audio_retired(sender, incarnation.value(), grant.value(),
                                                       session.value(), proof.value()));
    }
    case dbus_contract::kReplyAudioFocusIndex: {
        const auto incarnation = cursor.read_u64();
        const auto registration = cursor.read_u64();
        const auto session = cursor.read_u64();
        const auto grant = cursor.read_u64();
        const auto request = cursor.read_u64();
        const auto state = cursor.read_u32();
        if (!incarnation || !registration || !session || !grant || !request || !state ||
            !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.reply_audio_focus(sender, incarnation.value(), registration.value(),
                                                   session.value(), grant.value(), request.value(),
                                                   state.value()));
    }
    case dbus_contract::kSetAudioFocusIndex: {
        const auto incarnation = cursor.read_u64();
        const auto grant = cursor.read_u64();
        const auto session = cursor.read_u64();
        const auto state = cursor.read_u32();
        if (!incarnation || !grant || !session || !state || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        return from_void(service.set_audio_focus(sender, incarnation.value(), grant.value(),
                                                 session.value(), state.value()));
    }
    case dbus_contract::kAdoptBondedPhoneIndex: {
        const auto address = cursor.read_string();
        const auto adapter = cursor.read_string();
        if (!address || !adapter || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto adopted = service.adopt_bonded_phone(sender, address.value(), adapter.value());
        return adopted ? ok(adopted.value().value)
                       : error_reply(error_name_for(adopted.error().code()),
                                     adopted.error().message());
    }
    case dbus_contract::kLookupPhoneIndex: {
        const auto address = cursor.read_string();
        const auto adapter = cursor.read_string();
        if (!address || !adapter || !body_consumed(cursor)) {
            return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "malformed arguments");
        }
        const auto found = service.lookup_phone(sender, address.value(), adapter.value());
        return found ? ok(found.value().value)
                     : error_reply(error_name_for(found.error().code()),
                                   found.error().message());
    }
    default: return error_reply("org.freedesktop.DBus.Error.UnknownMethod", "unknown member");
    }
}

} // namespace

std::optional<OutboundReply> ControlDispatcher::handle(const IncomingCall& call) const {
    if (call.type != WireType::method_call) {
        return std::nullopt;
    }
    if (call.path != kContractObjectPath) {
        return error_reply("org.freedesktop.DBus.Error.UnknownObject", "unknown object path");
    }
    if (!is_unique_name(call.sender.value)) {
        return error_reply("org.freedesktop.DBus.Error.Failed", "missing daemon-stamped sender");
    }
    if (call.interface_name == kIntrospectableInterface) {
        if (call.member != "Introspect" || !call.signature.empty() || !call.body.empty()) {
            return error_reply("org.freedesktop.DBus.Error.UnknownMethod", "unknown member");
        }
        return ok(std::string{introspection_xml()});
    }
    if (call.interface_name == kPropertiesInterface) {
        return dispatch_properties(call);
    }
    if (call.interface_name != kContractInterface) {
        if (call.interface_name.compare(0, kContractNamePrefix.size(), kContractNamePrefix) == 0) {
            return error_reply(kUnsupportedMajorError, "unsupported contract major version");
        }
        return error_reply("org.freedesktop.DBus.Error.UnknownInterface", "unknown interface");
    }
    std::size_t index = dbus_contract::kMethodNames.size();
    for (std::size_t candidate = 0; candidate < dbus_contract::kMethodNames.size(); ++candidate) {
        if (dbus_contract::kMethodNames[candidate] == call.member) {
            index = candidate;
            break;
        }
    }
    if (index == dbus_contract::kMethodNames.size()) {
        return error_reply("org.freedesktop.DBus.Error.UnknownMethod", "unknown member");
    }
    if (call.signature != dbus_contract::kMethodInSignatures[index]) {
        return error_reply("org.freedesktop.DBus.Error.InvalidArgs", "unexpected signature");
    }
    return dispatch_member(service_, call.sender, index, call.body);
}

} // namespace aa::ipc
