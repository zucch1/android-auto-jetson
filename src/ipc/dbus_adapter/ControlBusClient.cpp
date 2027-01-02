// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/ControlBusClient.hpp>

#include <aa/ipc/Contract.hpp>

#include "BusConnection.hpp"
#include "BusIo.hpp"
#include "BusWire.hpp"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <poll.h>

namespace aa::ipc {

namespace {

using dbus_adapter::BusConnection;
using dbus_adapter::Cursor;
using dbus_adapter::MessageWriter;
using dbus_adapter::MessageType;
using dbus_adapter::ParsedMessage;

constexpr int kMaxSkippedMessages = 512;
constexpr int kMaxForgedReplies = 32;
constexpr std::size_t kMaxPendingSignals = 1024;
constexpr int kMaxFramesPerNonBlockingWait = 16;
constexpr int kPollCapMs = 2000;

// Whole milliseconds until `when` on the monotonic clock, rounded up, >= 0.
std::int64_t until_ms(std::chrono::steady_clock::time_point when) {
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(when - std::chrono::steady_clock::now());
    return left.count() > 0 ? left.count() : 0;
}

constexpr std::string_view kMarginsStatus = "GetContentMarginsStatus";

[[nodiscard]] ErrorCode error_code_for(std::string_view error_name) {
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.PeerUnauthorized") {
        return ErrorCode::ipc_peer_unauthorized;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.ConsumerRejected") {
        return ErrorCode::ipc_consumer_rejected;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.QueueFull") {
        return ErrorCode::ipc_queue_full;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.IllegalTransition") {
        return ErrorCode::session_illegal_transition;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.NotWiredCandidate") {
        return ErrorCode::trust_not_wired_candidate;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.ApprovalPending") {
        return ErrorCode::trust_approval_pending;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.NotDurable") {
        return ErrorCode::trust_store_not_durable;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.StaleIncarnation") {
        return ErrorCode::ipc_stale_incarnation;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.StaleState") {
        return ErrorCode::ipc_stale_state;
    }
    if (error_name == "org.freedesktop.DBus.Error.Failed") {
        return ErrorCode::transport_io;
    }
    if (error_name == "org.custom.AndroidAutoReceiver1.Error.MalformedRequest" ||
        error_name == "org.custom.AndroidAutoReceiver1.Error.UnsupportedContractMajor" ||
        error_name == "org.freedesktop.DBus.Error.InvalidArgs" ||
        error_name == "org.freedesktop.DBus.Error.UnknownMethod" ||
        error_name == "org.freedesktop.DBus.Error.UnknownInterface" ||
        error_name == "org.freedesktop.DBus.Error.UnknownObject") {
        return ErrorCode::ipc_malformed_request;
    }
    return ErrorCode::ipc_malformed_request;
}

[[nodiscard]] bool is_unique_name(std::string_view name) {
    return name.size() >= 2 && name.front() == ':';
}

[[nodiscard]] core::Result<std::map<std::string, std::string>> parse_string_map(
    Cursor& cursor, std::size_t end, std::size_t max_entries = 16) {
    if (!cursor.align(8)) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    std::map<std::string, std::string> entries;
    while (cursor.position() < end) {
        if (!cursor.align(8)) {
            return Error{ErrorCode::ipc_malformed_request};
        }
        auto key = cursor.read_string();
        auto value = cursor.read_string();
        if (!key.has_value() || !value.has_value() || entries.size() >= max_entries) {
            return Error{ErrorCode::ipc_malformed_request};
        }
        entries.insert_or_assign(std::move(key.value()), std::move(value.value()));
    }
    if (cursor.position() != end) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    return entries;
}

core::Result<std::map<std::string, std::string>> parse_map_reply(
    std::span<const std::uint8_t> body, std::size_t max_entries = 16, std::size_t max_bytes = 4096) {
    Cursor cursor(body);
    const auto length = cursor.read_u32();
    if (!length.has_value() || length.value() > max_bytes || !cursor.align(8)) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    const std::size_t end = cursor.position() + length.value();
    if (end > body.size()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    auto entries = parse_string_map(cursor, end, max_entries);
    if (!entries.has_value() || !cursor.done()) {
        return entries.has_value() ? core::Result<std::map<std::string, std::string>>{
                                         Error{ErrorCode::ipc_malformed_request}}
                                   : entries;
    }
    return entries;
}

core::Result<std::vector<std::map<std::string, std::string>>> parse_map_array_reply(
    std::span<const std::uint8_t> body) {
    Cursor cursor(body);
    const auto outer_length = cursor.read_u32();
    if (!outer_length.has_value() || outer_length.value() > dbus_adapter::kMaxMessageBytes ||
        !cursor.align(4)) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    const std::size_t outer_end = cursor.position() + outer_length.value();
    if (outer_end > body.size()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    std::vector<std::map<std::string, std::string>> entries;
    while (cursor.position() < outer_end) {
        if (entries.size() >= 256) {
            return Error{ErrorCode::ipc_malformed_request};
        }
        const auto inner_length = cursor.read_u32();
        if (!inner_length.has_value() || inner_length.value() > 4096 || !cursor.align(8)) {
            return Error{ErrorCode::ipc_malformed_request};
        }
        const std::size_t inner_end = cursor.position() + inner_length.value();
        if (inner_end > outer_end) {
            return Error{ErrorCode::ipc_malformed_request};
        }
        auto entry = parse_string_map(cursor, inner_end);
        if (!entry.has_value()) {
            return entry.error();
        }
        entries.push_back(std::move(entry.value()));
    }
    if (cursor.position() != outer_end || !cursor.done()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    return entries;
}

MessageWriter method_call(const BusName& owner, std::string_view member,
                          std::string_view signature, MessageWriter writer = {}) {
    writer.destination(owner.value)
        .path(kContractObjectPath)
        .interface_name(kContractInterface)
        .member(member)
        .body_signature(signature);
    return writer;
}

core::Result<std::map<std::string, std::string>> margins_status_reply(const ParsedMessage& reply) {
    if (reply.type == MessageType::error_reply) return Error{error_code_for(reply.error_name)};
    return parse_map_reply(reply.body, 32);
}

} // namespace

struct ControlBusClient::Impl final {
    std::optional<BusConnection> connection{};
    bool descriptors{};
    std::deque<ContractSignal> pending{};
    std::optional<BusName> owner_cache{};
    std::optional<BusName> consumer_name{};
    // Nonblocking calls with no arguments, at most one outstanding per member.
    struct Query {
        std::uint32_t serial;
        BusName owner;
        dbus_adapter::bus_io::Deadline deadline;
        std::optional<ParsedMessage> reply;
    };
    std::map<std::string, Query, std::less<>> queries;

    [[nodiscard]] core::Result<BusName> resolve_owner() {
        auto owner = connection->get_name_owner(BusName{std::string{kContractBusName}});
        if (!owner.has_value()) {
            owner_cache.reset();
            return owner.error();
        }
        owner_cache = owner.value();
        return owner.value();
    }

    void park_signal(const ParsedMessage& message) {
        if (!is_unique_name(message.sender) || message.interface_name != kContractInterface) {
            return;
        }
        if (owner_cache.has_value() && message.sender != owner_cache->value) {
            return;
        }
        ContractSignal signal{};
        signal.member = message.member;
        Cursor cursor(message.body);
        if (message.member == "StateChanged") {
            auto projection = cursor.read_string();
            auto consumer = cursor.read_u64();
            if (!projection.has_value() || !consumer.has_value() || !cursor.done()) {
                return;
            }
            signal.projection = projection.value() == "projecting" ? ProjectionState::projecting
                                                                   : ProjectionState::stopped;
            signal.consumer = core::ConsumerId{consumer.value()};
        } else if (message.member == "PairingRequest" || message.member == "PairingOpened" ||
                   message.member == "PairingClosed") {
            auto request = cursor.read_u64();
            if (!request.has_value() || !cursor.done()) {
                return;
            }
            signal.request = core::PairingRequestId{request.value()};
        } else if (message.member == "PairingCompleted") {
            auto request = cursor.read_u64();
            auto outcome = cursor.read_string();
            if (!request.has_value() || !outcome.has_value() || !cursor.done()) {
                return;
            }
            signal.request = core::PairingRequestId{request.value()};
            signal.outcome = std::move(outcome.value());
        } else if (message.member == "DiagnosticEvent") {
            auto severity = cursor.read_string();
            auto event = cursor.read_string();
            auto subject = cursor.read_u64();
            if (!severity.has_value() || !event.has_value() || !subject.has_value() ||
                !cursor.done()) {
                return;
            }
            if (severity.value() == "info") {
                signal.severity = DiagnosticSeverity::info;
            } else if (severity.value() == "warning") {
                signal.severity = DiagnosticSeverity::warning;
            } else if (severity.value() == "error") {
                signal.severity = DiagnosticSeverity::error;
            } else {
                return;
            }
            signal.event = std::move(event.value());
            signal.subject = subject.value();
        } else if (message.member == "PhonesChanged") {
            if (!cursor.done() || !message.signature.empty()) return;
        } else if (message.member == "ResourceChanged") {
            auto incarnation = cursor.read_u64();
            auto registration = cursor.read_u64();
            auto resource = cursor.read_string();
            auto number = cursor.read_u64();
            auto state = cursor.read_string();
            auto reason = cursor.read_string();
            if (!incarnation || !registration || !resource || !number || !state || !reason ||
                !cursor.done()) {
                return;
            }
            signal.incarnation = incarnation.value();
            signal.registration = core::ConsumerId{registration.value()};
            signal.resource = std::move(resource.value());
            signal.grant_number = number.value();
            signal.resource_state = std::move(state.value());
            signal.reason = std::move(reason.value());
        } else if (message.member == "AudioFocusRequested" || message.member == "AudioStateChanged") {
            auto incarnation = cursor.read_u64();
            auto registration = cursor.read_u64();
            auto session = cursor.read_u64();
            auto grant = cursor.read_u64();
            if (!incarnation || !registration || !session || !grant) return;
            signal.incarnation = incarnation.value();
            signal.registration = core::ConsumerId{registration.value()};
            signal.session = session.value();
            signal.grant_number = grant.value();
            if (message.member == "AudioFocusRequested") {
                auto request = cursor.read_u64();
                auto type = cursor.read_u32();
                auto stream = cursor.read_string();
                if (!request || !type || !stream || !cursor.done()) return;
                signal.focus_request = request.value();
                signal.focus_type = type.value();
            } else {
                auto state = cursor.read_string();
                auto cause = cursor.read_string();
                if (!state || !cause || !cursor.done()) return;
                signal.resource_state = std::move(state.value());
                signal.reason = std::move(cause.value());
            }
        } else {
            return;
        }
        pending.push_back(std::move(signal));
    }

    bool collect_query_reply(ParsedMessage& message) {
        if ((message.type != MessageType::method_return && message.type != MessageType::error_reply) ||
            message.destination != connection->unique_name().value) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        for (auto& [member, query] : queries) {
            if (query.reply || message.reply_serial != query.serial || message.sender != query.owner.value ||
                now >= query.deadline) {
                continue;
            }
            query.reply.emplace(std::move(message));
            return true;
        }
        return false;
    }

    void cancel_query(std::string_view member) {
        if (const auto found = queries.find(member); found != queries.end()) queries.erase(found);
    }

    // Starts or collects one call. Empty while the reply is outstanding.
    [[nodiscard]] core::Result<std::optional<ParsedMessage>> poll_query(std::string_view member) {
        if (connection->native_handle() < 0) return Error{ErrorCode::transport_closed};
        if (const auto found = queries.find(member); found != queries.end()) {
            if (found->second.reply) {
                auto reply = std::move(*found->second.reply);
                queries.erase(found);
                return std::optional{std::move(reply)};
            }
            if (std::chrono::steady_clock::now() >= found->second.deadline) {
                queries.erase(found);
                return Error{ErrorCode::timeout};
            }
            return std::optional<ParsedMessage>{};
        }
        // Registration pins the receiver owner. Resolving it here would block.
        if (!owner_cache) return Error{ErrorCode::ipc_consumer_rejected};
        const auto serial = connection->try_send_message(MessageType::method_call,
                                                         method_call(*owner_cache, member, ""));
        if (!serial) return serial.error();
        queries.emplace(std::string{member},
                        Query{serial.value(), *owner_cache, dbus_adapter::bus_io::deadline(), {}});
        return std::optional<ParsedMessage>{};
    }

    [[nodiscard]] core::Result<ParsedMessage> exchange(std::string_view member,
                                                       std::string_view signature,
                                                       const MessageWriter& body) {
        // Refuse before sending if the local signal buffer cannot hold the worst-case
        // number of signals this call may park, so no call is executed on the server
        // and no signal read after send is ever dropped.
        if (pending.size() + static_cast<std::size_t>(kMaxSkippedMessages) > kMaxPendingSignals) {
            return Error{ErrorCode::transport_queue_full};
        }
        const auto owner = owner_cache.has_value()
                               ? core::Result<BusName>{*owner_cache}
                               : resolve_owner();
        if (!owner.has_value()) {
            return owner.error();
        }
        const auto serial = connection->send_message(
            MessageType::method_call, method_call(owner.value(), member, signature, body));
        if (!serial.has_value()) {
            return serial.error();
        }
        int forged_count = 0;
        connection->deadline(dbus_adapter::bus_io::deadline());
        struct ClearDeadline {
            BusConnection& target;
            ~ClearDeadline() { target.clear_deadline(); }
        } clear_deadline{*connection};
        for (int skipped = 0; skipped < kMaxSkippedMessages; ++skipped) {
            auto message = connection->read_message();
            if (!message.has_value()) {
                if (message.error().code() == ErrorCode::transport_message_dropped) {
                    continue;
                }
                return forged_count > 0 ? core::Result<ParsedMessage>{Error{
                                              ErrorCode::transport_unauthorized_peer}}
                                        : core::Result<ParsedMessage>{message.error()};
            }
            if (message.value().type == MessageType::signal) {
                park_signal(message.value());
                continue;
            }
            if (collect_query_reply(message.value())) continue;
            const bool is_reply = message.value().type == MessageType::method_return ||
                                  message.value().type == MessageType::error_reply;
            if (!is_reply || message.value().reply_serial != serial.value()) {
                continue;
            }
            const bool from_expected = message.value().sender == owner.value().value;
            const bool to_us = message.value().destination == connection->unique_name().value;
            if (!from_expected || !to_us) {
                if (++forged_count >= kMaxForgedReplies) {
                    return Error{ErrorCode::transport_unauthorized_peer};
                }
                continue;
            }
            return message;
        }
        return Error{forged_count > 0 ? ErrorCode::transport_unauthorized_peer
                                      : ErrorCode::transport_io};
    }

    [[nodiscard]] core::Result<void> exchange_void(std::string_view member,
                                                   std::string_view signature,
                                                   const MessageWriter& body) {
        auto reply = exchange(member, signature, body);
        if (!reply.has_value()) {
            return reply.error();
        }
        if (reply.value().type == MessageType::error_reply) {
            return Error{error_code_for(reply.value().error_name)};
        }
        Cursor cursor(reply.value().body);
        return cursor.done() ? core::Result<void>{} : core::Result<void>{Error{ErrorCode::ipc_malformed_request}};
    }
};

core::Result<ControlBusClient> ControlBusClient::connect(Signals signals, bool descriptors) {
    auto connection = BusConnection::connect_session(descriptors);
    if (!connection.has_value()) {
        return connection.error();
    }
    auto impl = std::make_unique<Impl>();
    impl->connection = std::move(connection.value());
    impl->descriptors = descriptors;
    if (signals == Signals::subscribe) {
        const auto matched = impl->connection->add_match(
            std::string_view{"type='signal',interface='org.custom.AndroidAutoReceiver1'"});
        if (!matched.has_value()) {
            return matched.error();
        }
    } else if (signals != Signals::ignore) {
        // The daemon resolves a well-known sender to its current owner, so
        // broadcasts from any other connection never reach this socket.
        std::vector<std::string> rules;
        for (const std::string_view member : {"PairingClosed", "PairingCompleted", "StateChanged"}) {
            if (member == "StateChanged" && signals == Signals::pairing_results) continue;
            rules.push_back("type='signal',sender='" + std::string{kContractBusName} +
                            "',path='" + std::string{kContractObjectPath} +
                            "',interface='" + std::string{kContractInterface} +
                            "',member='" + std::string{member} + "'");
        }
        // One round trip for all rules: attach runs on the display's GUI thread.
        const std::vector<std::string_view> views(rules.begin(), rules.end());
        const auto matched = impl->connection->add_matches(views);
        if (!matched.has_value()) {
            return matched.error();
        }
    }
    return ControlBusClient(std::move(impl));
}

ControlBusClient::ControlBusClient(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

ControlBusClient::~ControlBusClient() = default;

ControlBusClient::ControlBusClient(ControlBusClient&& other) noexcept = default;
ControlBusClient& ControlBusClient::operator=(ControlBusClient&& other) noexcept = default;

core::Result<std::optional<BusName>> ControlBusClient::receiver_owner() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    auto owner = impl_->connection->find_name_owner(BusName{std::string{kContractBusName}});
    if (owner) {
        impl_->owner_cache = owner.value();
    }
    return owner;
}

bool ControlBusClient::disconnected() const noexcept {
    const int fd = impl_ ? impl_->connection->native_handle() : -1;
    if (fd < 0) {
        return true;
    }
    ::pollfd socket{fd, 0, 0};
    return ::poll(&socket, 1, 0) > 0 && (socket.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0;
}

core::Result<core::ConsumerId> ControlBusClient::register_consumer(const BusName& consumer_name) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    if (impl_->consumer_name.has_value()) {
        // A populated registration is never replaced in place: the duplicate
        // request is rejected BEFORE another name is requested and the
        // existing name stays owned and tracked.
        return Error{ErrorCode::session_illegal_transition};
    }
    // Replies requested under an earlier registration describe its state.
    impl_->queries.clear();
    const auto owned = impl_->connection->request_name(consumer_name);
    if (!owned.has_value()) {
        return owned.error();
    }
    // ONE cleanup helper: after the name acquisition EVERY failure (exchange
    // / owner-resolution / transport failure, receiver error reply, malformed
    // registration reply including trailing bytes) best-effort releases the
    // just-acquired name so no lingering ownership outlives the failed
    // registration - the ORIGINAL registration error is what the caller sees.
    const auto unwind = [&](Error error) -> core::Result<core::ConsumerId> {
        static_cast<void>(impl_->connection->release_name(consumer_name));
        return error;
    };
    MessageWriter body;
    body.put_string(consumer_name.value);
    auto reply = impl_->exchange("RegisterConsumer", "s", body);
    if (!reply.has_value()) {
        return unwind(reply.error());
    }
    if (reply.value().type == MessageType::error_reply) {
        return unwind(Error{error_code_for(reply.value().error_name)});
    }
    Cursor cursor(reply.value().body);
    auto id = cursor.read_u64();
    if (!id.has_value() || !cursor.done()) {
        return unwind(Error{ErrorCode::ipc_malformed_request});
    }
    impl_->consumer_name = consumer_name;
    return core::ConsumerId{id.value()};
}

core::Result<void> ControlBusClient::unregister_consumer() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    auto unregistered = impl_->exchange_void("UnregisterConsumer", "", body);
    if (!unregistered.has_value()) {
        // Failure retains the tracked name (and its bus ownership): a retry
        // stays possible and a duplicate register stays rejected.
        return unregistered.error();
    }
    // Success releases the well-known name and resets the tracking so a
    // fresh registration is allowed. Polls started under it are dropped, and
    // a late reply then matches no query.
    impl_->queries.clear();
    if (impl_->consumer_name.has_value()) {
        static_cast<void>(impl_->connection->release_name(*impl_->consumer_name));
        impl_->consumer_name.reset();
    }
    return {};
}

core::Result<void> ControlBusClient::start_projection() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    return impl_->exchange_void("StartProjection", "", body);
}

core::Result<void> ControlBusClient::stop_projection() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    return impl_->exchange_void("StopProjection", "", body);
}

core::Result<void> ControlBusClient::set_video_path(std::string_view path) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(path);
    return impl_->exchange_void("SetVideoPath", "s", body);
}

core::Result<void> ControlBusClient::set_video_profile(std::string_view profile) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(profile);
    return impl_->exchange_void("SetVideoProfile", "s", body);
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_video_settings() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("GetVideoSettings", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) return Error{error_code_for(reply.value().error_name)};
    return parse_map_reply(reply.value().body, 32);
}

core::Result<std::vector<std::map<std::string, std::string>>> ControlBusClient::list_video_options() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("ListVideoOptions", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) return Error{error_code_for(reply.value().error_name)};
    return parse_map_array_reply(reply.value().body);
}

core::Result<void> ControlBusClient::report_video_path(std::uint64_t projection, std::string_view effective,
                                                       std::string_view cause, bool operator_override) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(projection).put_string(effective).put_string(cause).put_u32(operator_override ? 1U : 0U);
    return impl_->exchange_void("ReportVideoPath", "tssb", body);
}

core::Result<void> ControlBusClient::report_video_support(std::string_view path, std::string_view cause) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(path).put_string(cause);
    return impl_->exchange_void("ReportVideoSupport", "ss", body);
}

core::Result<void> ControlBusClient::set_projection_mode(std::string_view mode) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(mode);
    return impl_->exchange_void("SetProjectionMode", "s", body);
}

core::Result<void> ControlBusClient::set_transport_enabled(std::string_view transport, bool enabled) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(transport).put_u32(enabled ? 1U : 0U);
    return impl_->exchange_void("SetTransportEnabled", "sb", body);
}

core::Result<void> ControlBusClient::set_screen_visible(bool visible) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u32(visible ? 1U : 0U);
    return impl_->exchange_void("SetScreenVisible", "b", body);
}

core::Result<void> ControlBusClient::request_idr_recovery() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    return impl_->exchange_void("RequestIdrRecovery", "", body);
}

core::Result<void> ControlBusClient::set_display_viewport(Viewport viewport) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    body.put_u32(viewport.width).put_u32(viewport.height).put_u32(viewport.dpi);
    return impl_->exchange_void("SetDisplayViewport", "uuu", body);
}

core::Result<StateSnapshot> ControlBusClient::get_state() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    auto reply = impl_->exchange("GetState", "", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor(reply.value().body);
    auto projection = cursor.read_string();
    auto consumer = cursor.read_u64();
    if (!projection.has_value() || !consumer.has_value() || !cursor.done()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    StateSnapshot snapshot{};
    snapshot.projection = projection.value() == "projecting" ? ProjectionState::projecting
                                                             : ProjectionState::stopped;
    snapshot.consumer = core::ConsumerId{consumer.value()};
    return snapshot;
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_capabilities() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    auto reply = impl_->exchange("GetCapabilities", "", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_reply(reply.value().body);
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_extended_capabilities() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    auto reply = impl_->exchange("GetExtendedCapabilities", "", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_reply(reply.value().body, 64, 16384);
}

core::Result<std::uint64_t> ControlBusClient::ping() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    auto reply = impl_->exchange("Ping", "", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor(reply.value().body);
    auto stamp = cursor.read_u64();
    if (!stamp.has_value() || !cursor.done()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    return stamp.value();
}

core::Result<core::PairingRequestId> ControlBusClient::request_add_phone() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    auto reply = impl_->exchange("RequestAddPhone", "", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor(reply.value().body);
    auto id = cursor.read_u64();
    if (!id.has_value() || !cursor.done() || id.value() == 0) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    return core::PairingRequestId{id.value()};
}

core::Result<std::map<std::string, std::string>> ControlBusClient::pairing_candidate(
    core::PairingRequestId request) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    body.put_u64(request.value);
    auto reply = impl_->exchange("GetPairingCandidate", "t", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_reply(reply.value().body);
}

core::Result<std::vector<std::map<std::string, std::string>>> ControlBusClient::list_phones() {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    auto reply = impl_->exchange("ListPhones", "", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_array_reply(reply.value().body);
}

core::Result<std::string> ControlBusClient::set_content_margins(config::ContentMargins::Geometry geometry) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    // A status snapshot requested before the setter cannot report its outcome.
    impl_->cancel_query(kMarginsStatus);
    MessageWriter body;
    const auto [extent, margins] = geometry;
    body.put_u32(extent.width).put_u32(extent.height).put_u32(margins.top)
        .put_u32(margins.bottom).put_u32(margins.left).put_u32(margins.right);
    auto reply = impl_->exchange("SetContentMargins", "uuuuuu", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        // This client always sends a well-formed body, so InvalidArgs here is
        // the receiver refusing the geometry (unknown stream, too small a
        // pane), not a malformed request (#335).
        if (reply.value().error_name == "org.freedesktop.DBus.Error.InvalidArgs") {
            return Error{ErrorCode::invalid_argument};
        }
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor(reply.value().body);
    auto outcome = cursor.read_string();
    if (!outcome.has_value() || !cursor.done()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    return outcome.value();
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_display_description() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("GetDisplayDescription", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) return Error{error_code_for(reply.value().error_name)};
    return parse_map_reply(reply.value().body, 96, 16384);
}

core::Result<void> ControlBusClient::set_display_description(const std::map<std::string, std::string>& fields) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    // A new description clears offer_refused: a margins snapshot requested
    // before it could still report the cleared reason (#355).
    impl_->cancel_query(kMarginsStatus);
    MessageWriter body;
    body.put_string_map(fields);
    const auto reply = impl_->exchange("SetDisplayDescription", "a{ss}", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        // A well-formed body: InvalidArgs is the receiver refusing the values.
        if (reply.value().error_name == "org.freedesktop.DBus.Error.InvalidArgs") {
            return Error{ErrorCode::invalid_argument};
        }
        return Error{error_code_for(reply.value().error_name)};
    }
    if (!reply.value().body.empty()) return Error{ErrorCode::ipc_malformed_request};
    return {};
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_navigation_focus() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("GetNavigationFocus", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) return Error{error_code_for(reply.value().error_name)};
    return parse_map_reply(reply.value().body, 16, 1024);
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_day_night() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("GetDayNight", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) return Error{error_code_for(reply.value().error_name)};
    return parse_map_reply(reply.value().body, 16, 1024);
}

core::Result<void> ControlBusClient::set_location_provider(bool enabled) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u32(enabled ? 1U : 0U);
    return impl_->exchange_void("SetLocationProvider", "b", body);
}

core::Result<void> ControlBusClient::push_location(const std::map<std::string, std::string>& fields) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string_map(fields);
    const auto reply = impl_->exchange("PushLocation", "a{ss}", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        if (reply.value().error_name == "org.freedesktop.DBus.Error.InvalidArgs") {
            return Error{ErrorCode::invalid_argument};
        }
        return Error{error_code_for(reply.value().error_name)};
    }
    if (!reply.value().body.empty()) return Error{ErrorCode::ipc_malformed_request};
    return {};
}

core::Result<void> ControlBusClient::set_navigation_focus(std::string_view holder) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(holder);
    const auto reply = impl_->exchange("SetNavigationFocus", "s", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        if (reply.value().error_name == "org.freedesktop.DBus.Error.InvalidArgs") {
            return Error{ErrorCode::invalid_argument};
        }
        return Error{error_code_for(reply.value().error_name)};
    }
    if (!reply.value().body.empty()) return Error{ErrorCode::ipc_malformed_request};
    return {};
}

core::Result<void> ControlBusClient::set_day_night(std::string_view mode) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(mode);
    const auto reply = impl_->exchange("SetDayNight", "s", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        if (reply.value().error_name == "org.freedesktop.DBus.Error.InvalidArgs") {
            return Error{ErrorCode::invalid_argument};
        }
        return Error{error_code_for(reply.value().error_name)};
    }
    if (!reply.value().body.empty()) return Error{ErrorCode::ipc_malformed_request};
    return {};
}

core::Result<std::string> ControlBusClient::apply_settings_now() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("ApplySettingsNow", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) return Error{error_code_for(reply.value().error_name)};
    Cursor cursor(reply.value().body);
    auto outcome = cursor.read_string();
    if (!outcome.has_value() || !cursor.done()) return Error{ErrorCode::ipc_malformed_request};
    return outcome.value();
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_apply_status() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("GetApplyStatus", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) return Error{error_code_for(reply.value().error_name)};
    return parse_map_reply(reply.value().body, 32);
}

core::Result<std::vector<std::map<std::string, std::string>>> ControlBusClient::get_runtime_settings() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("GetRuntimeSettings", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) return Error{error_code_for(reply.value().error_name)};
    return parse_map_array_reply(reply.value().body);
}

namespace {
[[nodiscard]] core::Result<void> runtime_setting_reply(const core::Result<ParsedMessage>& reply) {
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        if (reply.value().error_name == "org.freedesktop.DBus.Error.InvalidArgs") {
            return Error{ErrorCode::invalid_argument};
        }
        return Error{error_code_for(reply.value().error_name)};
    }
    if (!reply.value().body.empty()) return Error{ErrorCode::ipc_malformed_request};
    return {};
}
} // namespace

core::Result<void> ControlBusClient::set_runtime_setting(std::string_view name, std::string_view value) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(name).put_string(value);
    return runtime_setting_reply(impl_->exchange("SetRuntimeSetting", "ss", body));
}

core::Result<void> ControlBusClient::reset_runtime_setting(std::string_view name) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(name);
    return runtime_setting_reply(impl_->exchange("ResetRuntimeSetting", "s", body));
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_content_margins_status() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange(kMarginsStatus, "", body);
    if (!reply) return reply.error();
    return margins_status_reply(reply.value());
}

core::Result<std::optional<std::map<std::string, std::string>>> ControlBusClient::poll_content_margins_status() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    auto reply = impl_->poll_query(kMarginsStatus);
    if (!reply) return reply.error();
    if (!reply.value()) return std::optional<std::map<std::string, std::string>>{};
    auto result = margins_status_reply(*reply.value());
    if (!result) return result.error();
    return std::optional{std::move(result.value())};
}

core::Result<std::optional<std::map<std::string, std::string>>> ControlBusClient::poll_video_settings() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    auto reply = impl_->poll_query("GetVideoSettings");
    if (!reply) return reply.error();
    if (!reply.value()) return std::optional<std::map<std::string, std::string>>{};
    const auto& message = *reply.value();
    if (message.type == MessageType::error_reply) return Error{error_code_for(message.error_name)};
    auto result = parse_map_reply(message.body, 32);
    if (!result) return result.error();
    return std::optional{std::move(result.value())};
}

core::Result<std::optional<std::vector<std::map<std::string, std::string>>>>
ControlBusClient::poll_video_options() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    auto reply = impl_->poll_query("ListVideoOptions");
    if (!reply) return reply.error();
    if (!reply.value()) return std::optional<std::vector<std::map<std::string, std::string>>>{};
    const auto& message = *reply.value();
    if (message.type == MessageType::error_reply) return Error{error_code_for(message.error_name)};
    auto result = parse_map_array_reply(message.body);
    if (!result) return result.error();
    return std::optional{std::move(result.value())};
}

core::Result<std::string> ControlBusClient::pairing_outcome(core::PairingRequestId request) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    body.put_u64(request.value);
    auto reply = impl_->exchange("GetPairingOutcome", "t", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor(reply.value().body);
    auto outcome = cursor.read_string();
    if (!outcome.has_value() || !cursor.done()) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    return outcome.value();
}

core::Result<void> ControlBusClient::confirm_phone_pairing(core::PairingRequestId request) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    body.put_u64(request.value);
    return impl_->exchange_void("ConfirmPhonePairing", "t", body);
}

core::Result<void> ControlBusClient::cancel_phone_pairing(core::PairingRequestId request) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    body.put_u64(request.value);
    return impl_->exchange_void("CancelPhonePairing", "t", body);
}

core::Result<void> ControlBusClient::forget_phone(core::PhoneId phone) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    MessageWriter body;
    body.put_u64(phone.value);
    return impl_->exchange_void("ForgetPhone", "t", body);
}

core::Result<void> ControlBusClient::start_session(
    std::uint64_t incarnation, std::string_view transport, core::PhoneId phone) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_string(transport).put_u64(phone.value);
    return impl_->exchange_void("StartSession", "tst", body);
}

core::Result<std::vector<std::map<std::string, std::string>>> ControlBusClient::list_attached_phones() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("ListAttachedPhones", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_array_reply(reply.value().body);
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_resources() {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    const auto reply = impl_->exchange("GetResources", "", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_reply(reply.value().body, 64, 16384);
}

core::Result<std::uint64_t> ControlBusClient::grant_resource(
    std::uint64_t incarnation, std::string_view resource, std::uint64_t want_id,
    std::uint64_t replaces, const std::map<std::string, std::string>& terms) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation)
        .put_string(resource)
        .put_u64(want_id)
        .put_u64(replaces)
        .put_string_map(terms);
    const auto reply = impl_->exchange("GrantResource", "tstta{ss}", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor(reply.value().body);
    const auto number = cursor.read_u64();
    if (!number || !cursor.done()) return Error{ErrorCode::ipc_malformed_request};
    return number.value();
}

core::Result<void> ControlBusClient::refuse_resource(
    std::uint64_t incarnation, std::string_view resource, std::uint64_t want_id,
    std::string_view reason) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_string(resource).put_u64(want_id).put_string(reason);
    return impl_->exchange_void("RefuseResource", "tsts", body);
}

core::Result<std::map<std::string, std::string>> ControlBusClient::revoke_resource(
    std::uint64_t incarnation, std::string_view resource, std::uint64_t number,
    std::uint32_t deadline_ms, std::string_view reason) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation)
        .put_string(resource)
        .put_u64(number)
        .put_u32(deadline_ms)
        .put_string(reason);
    const auto reply = impl_->exchange("RevokeResource", "tstus", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_reply(reply.value().body, 32, 8192);
}

core::Result<std::map<std::string, std::string>> ControlBusClient::get_grant(
    std::uint64_t incarnation, std::string_view resource, std::uint64_t number) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_string(resource).put_u64(number);
    const auto reply = impl_->exchange("GetGrant", "tst", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_reply(reply.value().body, 512, dbus_adapter::kMaxMessageBytes);
}

core::Result<std::map<std::string, std::string>> ControlBusClient::release_all(
    std::uint64_t incarnation, std::uint32_t deadline_ms, std::string_view reason) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_u32(deadline_ms).put_string(reason);
    const auto reply = impl_->exchange("ReleaseAll", "tus", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    return parse_map_reply(reply.value().body, 32, 8192);
}

core::Result<void> ControlBusClient::resume_grants(std::uint64_t incarnation,
                                                   std::uint64_t barrier) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_u64(barrier);
    return impl_->exchange_void("ResumeGrants", "tt", body);
}

core::Result<void> ControlBusClient::confirm_screen_retired(std::uint64_t incarnation,
                                                            std::uint64_t number,
                                                            std::uint64_t attachment) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_u64(number).put_u64(attachment);
    return impl_->exchange_void("ConfirmScreenRetired", "ttt", body);
}

core::Result<AudioEndpoint> ControlBusClient::open_audio(
    std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session, std::uint32_t version,
    std::uint32_t max_payload) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    // The daemon would drop the answer, and the call would only time out.
    if (!impl_->descriptors) return Error{ErrorCode::channel_unsupported_capability};
    MessageWriter body;
    body.put_u64(incarnation).put_u64(grant).put_u64(session).put_u32(version).put_u32(max_payload);
    const auto reply = impl_->exchange("OpenAudio", "tttuu", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor(reply.value().body);
    const auto index = cursor.read_u32();
    const auto got_version = cursor.read_u32();
    const auto got_payload = cursor.read_u32();
    if (reply.value().signature != "huu" || !index || index.value() != 0 || !got_version ||
        !got_payload || !cursor.done() || reply.value().descriptor.get() < 0) {
        return Error{ErrorCode::ipc_malformed_request};
    }
    return AudioEndpoint{reply.value().descriptor, got_version.value(), got_payload.value()};
}

core::Result<void> ControlBusClient::confirm_audio_retired(
    std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session, std::string_view proof) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_u64(grant).put_u64(session).put_string(proof);
    return impl_->exchange_void("ConfirmAudioRetired", "ttts", body);
}

core::Result<void> ControlBusClient::reply_audio_focus(
    std::uint64_t incarnation, std::uint64_t registration, std::uint64_t session,
    std::uint64_t grant, std::uint64_t request, std::uint32_t state) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_u64(registration).put_u64(session).put_u64(grant).put_u64(request)
        .put_u32(state);
    return impl_->exchange_void("ReplyAudioFocus", "tttttu", body);
}

core::Result<void> ControlBusClient::set_audio_focus(
    std::uint64_t incarnation, std::uint64_t grant, std::uint64_t session, std::uint32_t state) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_u64(incarnation).put_u64(grant).put_u64(session).put_u32(state);
    return impl_->exchange_void("SetAudioFocus", "tttu", body);
}

core::Result<core::PhoneId> ControlBusClient::adopt_bonded_phone(std::string_view address,
                                                                 std::string_view adapter) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(address).put_string(adapter);
    const auto reply = impl_->exchange("AdoptBondedPhone", "ss", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor{reply.value().body};
    const auto id = cursor.read_u64();
    if (!id || !cursor.done()) return Error{ErrorCode::ipc_malformed_request};
    return core::PhoneId{id.value()};
}

core::Result<core::PhoneId> ControlBusClient::lookup_phone(std::string_view address,
                                                           std::string_view adapter) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    MessageWriter body;
    body.put_string(address).put_string(adapter);
    const auto reply = impl_->exchange("LookupPhone", "ss", body);
    if (!reply) return reply.error();
    if (reply.value().type == MessageType::error_reply) {
        return Error{error_code_for(reply.value().error_name)};
    }
    Cursor cursor{reply.value().body};
    const auto id = cursor.read_u64();
    if (!id || !cursor.done()) return Error{ErrorCode::ipc_malformed_request};
    return core::PhoneId{id.value()};
}

core::Result<void> ControlBusClient::request_bus_name(const BusName& name) {
    if (!impl_) return Error{ErrorCode::transport_closed};
    return impl_->connection->request_name(name);
}

core::Result<ControlBusClient::ContractSignal> ControlBusClient::wait_signal(
    core::Milliseconds timeout) {
    if (!impl_) {
        return Error{ErrorCode::transport_closed};
    }
    const bool block_forever = timeout.count < 0;
    const bool non_blocking = timeout.count == 0;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout.count);
    int examined = 0; // counted only for non-blocking waits
    for (;;) {
        if (!impl_->pending.empty()) {
            auto signal = std::move(impl_->pending.front());
            impl_->pending.pop_front();
            return signal;
        }
        if (impl_->connection->native_handle() < 0) return Error{ErrorCode::transport_closed};
        int limit = 0;
        if (non_blocking) {
            // Skipped frames (foreign senders, other traffic, drops) count too:
            // readable traffic must not hold a non-blocking caller here.
            if (examined++ >= kMaxFramesPerNonBlockingWait) return Error{ErrorCode::timeout};
        } else if (block_forever) {
            limit = -1;
        } else {
            const auto remaining = until_ms(deadline);
            // The deadline ends the wait even while traffic stays readable.
            if (remaining <= 0) return Error{ErrorCode::timeout};
            limit = remaining > kPollCapMs ? kPollCapMs : static_cast<int>(remaining);
        }
        if (!non_blocking && impl_->connection->frame_pending()) {
            // Wake by the stall deadline, kept on the monotonic clock by the
            // connection, so interrupted polls cannot push the closure out.
            const auto stall = until_ms(impl_->connection->stall_deadline());
            if (limit < 0 || stall < limit) limit = static_cast<int>(stall);
        }
        ::pollfd descriptor{impl_->connection->native_handle(), POLLIN, 0};
        const int ready = ::poll(&descriptor, 1, limit);
        if (ready < 0) {
            if (errno != EINTR) return Error{ErrorCode::transport_io};
            // The remaining time is recomputed above. A partial frame still
            // reads below, which closes it once its stall deadline passes.
            if (!impl_->connection->frame_pending()) continue;
        }
        // With a partial frame buffered, an idle poll still reads so a peer
        // stalled mid-frame is detected.
        if (ready <= 0 && !impl_->connection->frame_pending()) {
            if (non_blocking) return Error{ErrorCode::timeout};
            continue; // a capped poll may end before the deadline does
        }
        auto message = impl_->connection->try_read_message();
        if (!message.has_value()) {
            if (message.error().code() == ErrorCode::transport_message_dropped) {
                continue;
            }
            return message.error();
        }
        if (!message.value().has_value()) {
            if (non_blocking) return Error{ErrorCode::timeout};
            continue;
        }
        if (message.value()->type == MessageType::signal) {
            impl_->park_signal(*message.value());
        } else {
            impl_->collect_query_reply(*message.value());
        }
    }
}

const BusName& ControlBusClient::unique_name() const noexcept {
    static const BusName empty{};
    return impl_ ? impl_->connection->unique_name() : empty;
}

} // namespace aa::ipc
