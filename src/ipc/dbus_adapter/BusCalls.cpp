// SPDX-License-Identifier: GPL-3.0-or-later
#include "BusConnection.hpp"

#include "BusIo.hpp"

#include <algorithm>
#include <span>
#include <string_view>
#include <vector>
#include <utility>

namespace aa::ipc::dbus_adapter {

namespace {

constexpr int kMaxSkippedMessages = 512;
constexpr int kMaxForgedReplies = 32;
// org.freedesktop.DBus.RequestName wire constants, defined locally with the
// wire's own names (this adapter intentionally links NO external D-Bus
// library): the request flag and the four DBUS_REQUEST_NAME_REPLY_* outcomes.
constexpr std::uint32_t DBUS_NAME_FLAG_DO_NOT_QUEUE = 0x4;
constexpr std::uint32_t kRequestNamePrimaryOwner = 1;
constexpr std::uint32_t kRequestNameInQueue = 2;
constexpr std::uint32_t kRequestNameExists = 3;
constexpr std::uint32_t kRequestNameAlreadyOwner = 4;
constexpr std::string_view kDaemonName = "org.freedesktop.DBus";
constexpr std::string_view kDaemonPath = "/org/freedesktop/DBus";

} // namespace

core::Result<std::uint32_t> BusConnection::send_message(MessageType type,
                                                        const MessageWriter& message, bool sensitive) {
    if (message.descriptor().get() >= 0 && !descriptors_) return Error{ErrorCode::transport_io};
    const std::uint32_t serial = next_serial_++;
    auto bytes = message.build(type, serial);
    const core::SecretScope wipe_bytes{bytes, sensitive};
    std::size_t written = 0;
    const auto sent = bus_io::write_full(fd_, bytes, deadline_.value_or(bus_io::deadline()), &written,
                                         message.descriptor().get());
    if (!sent.has_value()) {
        if (written != 0 || sent.error().code() == ErrorCode::transport_closed) close_connection();
        return sent.error();
    }
    return serial;
}

core::Result<std::uint32_t> BusConnection::try_send_message(MessageType type,
                                                            const MessageWriter& message) {
    if (fd_ < 0) return Error{ErrorCode::transport_closed};
    const auto serial = next_serial_++;
    const auto bytes = message.build(type, serial);
    const auto count = ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return Error{ErrorCode::timeout};
    }
    if (count < 0 || static_cast<std::size_t>(count) != bytes.size()) {
        close_connection();
        return Error{ErrorCode::transport_closed};
    }
    return serial;
}

core::Result<ParsedMessage> BusConnection::await_reply(std::uint32_t serial,
                                                       const BusName& expected_sender, bool sensitive) {
    return await_any_reply(std::span{&serial, 1}, expected_sender, sensitive);
}

core::Result<ParsedMessage> BusConnection::await_any_reply(std::span<const std::uint32_t> serials,
                                                           const BusName& expected_sender, bool sensitive) {
    sensitive_receive_ = sensitive_receive_ || sensitive;
    int forged_count = 0;
    const auto previous = deadline_;
    deadline_ = deadline_.value_or(bus_io::deadline());
    struct Restore {
        decltype(deadline_)& target;
        decltype(deadline_) value;
        ~Restore() { target = value; }
    } restore{deadline_, previous};
    for (int skipped = 0; skipped < kMaxSkippedMessages; ++skipped) {
        auto message = read_message(sensitive);
        if (!message.has_value()) {
            if (message.error().code() == ErrorCode::transport_message_dropped) {
                continue;
            }
            return forged_count > 0
                       ? core::Result<ParsedMessage>{Error{ErrorCode::transport_unauthorized_peer}}
                       : core::Result<ParsedMessage>{message.error()};
        }
        core::SecretScope wipe_body{message.value().body, sensitive_receive_};
        const bool is_reply = message.value().type == MessageType::method_return ||
                              message.value().type == MessageType::error_reply;
        if (!is_reply || std::find(serials.begin(), serials.end(), message.value().reply_serial) ==
                             serials.end()) {
            continue;
        }
        const bool from_expected = message.value().sender == expected_sender.value;
        const bool to_us = unique_name_.value.empty()
                               ? !message.value().destination.empty() &&
                                     message.value().destination.front() == ':'
                               : message.value().destination == unique_name_.value;
        if (!from_expected || !to_us) {
            if (++forged_count >= kMaxForgedReplies) {
                return Error{ErrorCode::transport_unauthorized_peer};
            }
            continue;
        }
        wipe_body.release();
        return message;
    }
    return Error{forged_count > 0 ? ErrorCode::transport_unauthorized_peer : ErrorCode::transport_io};
}

core::Result<void> BusConnection::send_reply(std::uint32_t reply_serial, const BusName& destination,
                                             const OutboundReply& reply) {
    MessageWriter writer;
    writer.reply_serial(reply_serial).destination(destination.value);
    if (reply.is_error) {
        writer.error_name(reply.error_name).body_signature("s");
        const auto* message = std::get_if<std::string>(&reply.body);
        writer.put_string(message != nullptr ? *message : "dispatch error");
        const auto sent = send_message(MessageType::error_reply, writer);
        return sent.has_value() ? core::Result<void>{} : core::Result<void>{sent.error()};
    }
    switch (reply.body.index()) {
    case 1:
        writer.body_signature("t").put_u64(std::get<std::uint64_t>(reply.body));
        break;
    case 2:
        writer.body_signature("s").put_string(std::get<std::string>(reply.body));
        break;
    case 3: {
        const auto& state = std::get<StateSnapshot>(reply.body);
        writer.body_signature("st")
            .put_string(to_string(state.projection))
            .put_u64(state.consumer.value);
        break;
    }
    case 4:
        writer.body_signature("a{ss}").put_string_map(std::get<std::map<std::string, std::string>>(reply.body));
        break;
    case 5:
        writer.body_signature("v").put_string_variant(std::get<StringPropertyValue>(reply.body).value);
        break;
    case 6:
        writer.body_signature("a{sv}").put_property_dict(std::get<PropertyDictionary>(reply.body).entries);
        break;
    case 7:
        writer.body_signature("aa{ss}")
            .put_string_map_array(std::get<std::vector<std::map<std::string, std::string>>>(reply.body));
        break;
    case 8: {
        const auto& audio = std::get<AudioEndpoint>(reply.body);
        writer.body_signature("huu").put_descriptor(audio.fd).put_u32(audio.version).put_u32(audio.max_payload);
        break;
    }
    default:
        break;
    }
    const auto sent = send_message(MessageType::method_return, writer);
    return sent.has_value() ? core::Result<void>{} : core::Result<void>{sent.error()};
}

core::Result<ParsedMessage> BusConnection::call(std::string_view member,
                                                std::string_view body_signature,
                                                MessageWriter body) {
    body.destination(kDaemonName)
        .path(kDaemonPath)
        .interface_name(kDaemonName)
        .member(member)
        .body_signature(body_signature);
    const auto sent = send_message(MessageType::method_call, body);
    if (!sent.has_value()) {
        return sent.error();
    }
    return await_reply(sent.value(), BusName{std::string{kDaemonName}});
}

core::Result<void> BusConnection::request_name(const BusName& name) {
    MessageWriter body;
    // DBUS_NAME_FLAG_DO_NOT_QUEUE: a name held by someone else is refused
    // EXISTS immediately. Without the flag the daemon QUEUES this connection
    // for the name - the call reports failure but the pending ownership is
    // never cancelled and this connection silently becomes the owner later.
    body.put_string(name.value).put_u32(DBUS_NAME_FLAG_DO_NOT_QUEUE);
    const auto reply = call("RequestName", "su", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{ErrorCode::transport_io};
    }
    const auto outcome = reply_u32(reply.value());
    if (!outcome.has_value()) {
        return outcome.error();
    }
    switch (outcome.value()) {
    case kRequestNamePrimaryOwner:
    case kRequestNameAlreadyOwner:
        return {};
    case kRequestNameInQueue:
    case kRequestNameExists:
    default:
        return Error{ErrorCode::transport_unavailable};
    }
}

core::Result<void> BusConnection::release_name(const BusName& name) {
    MessageWriter body;
    body.put_string(name.value);
    const auto reply = call("ReleaseName", "s", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        return Error{ErrorCode::transport_io};
    }
    const auto outcome = reply_u32(reply.value());
    return outcome.has_value() ? core::Result<void>{} : core::Result<void>{outcome.error()};
}

core::Result<void> BusConnection::add_match(std::string_view rule) {
    return add_matches(std::span{&rule, 1});
}

core::Result<void> BusConnection::add_matches(std::span<const std::string_view> rules) {
    // Every call goes out before any reply is read, so the batch costs one
    // round trip instead of one per rule.
    std::vector<std::uint32_t> serials;
    serials.reserve(rules.size());
    for (const auto rule : rules) {
        MessageWriter body;
        body.put_string(rule);
        body.destination(kDaemonName)
            .path(kDaemonPath)
            .interface_name(kDaemonName)
            .member("AddMatch")
            .body_signature("s");
        const auto sent = send_message(MessageType::method_call, body);
        if (!sent.has_value()) {
            return sent.error();
        }
        serials.push_back(sent.value());
    }
    // Replies may arrive in any order; the first error among them fails the batch.
    while (!serials.empty()) {
        const auto reply = await_any_reply(serials, BusName{std::string{kDaemonName}});
        if (!reply.has_value()) {
            return reply.error();
        }
        if (reply.value().type != MessageType::method_return || !reply.value().body.empty()) {
            return Error{ErrorCode::transport_io};
        }
        std::erase(serials, reply.value().reply_serial);
    }
    return {};
}

core::Result<std::optional<BusName>> BusConnection::find_name_owner(const BusName& name) {
    MessageWriter body;
    body.put_string(name.value);
    const auto reply = call("GetNameOwner", "s", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        if (reply.value().error_name == "org.freedesktop.DBus.Error.NameHasNoOwner") {
            return std::optional<BusName>{};
        }
        return Error{ErrorCode::transport_io};
    }
    auto owner = reply_string(reply.value());
    if (!owner.has_value()) {
        return owner.error();
    }
    return std::optional<BusName>{BusName{std::move(owner.value())}};
}

core::Result<BusName> BusConnection::get_name_owner(const BusName& name) {
    auto owner = find_name_owner(name);
    if (!owner) {
        return owner.error();
    }
    if (!owner.value()) {
        return Error{ErrorCode::ipc_peer_unauthorized};
    }
    return std::move(*owner.value());
}

core::Result<bool> BusConnection::name_has_owner(const BusName& name) {
    MessageWriter body;
    body.put_string(name.value);
    const auto reply = call("NameHasOwner", "s", body);
    if (!reply) return reply.error();
    if (reply.value().type != MessageType::method_return || reply.value().signature != "b")
        return Error{ErrorCode::transport_io};
    Cursor cursor{reply.value().body};
    const auto owned = cursor.read_u32();
    if (!owned || owned.value() > 1 || !cursor.done())
        return Error{ErrorCode::transport_malformed_frame};
    return owned.value() == 1;
}

core::Result<std::uint32_t> BusConnection::get_connection_unix_uid(const BusName& name) {
    MessageWriter body;
    body.put_string(name.value);
    const auto reply = call("GetConnectionUnixUser", "s", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        if (reply.value().error_name == "org.freedesktop.DBus.Error.NameHasNoOwner") {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        return Error{ErrorCode::transport_io};
    }
    return reply_u32(reply.value());
}

core::Result<std::uint32_t> BusConnection::get_connection_unix_pid(const BusName& name) {
    MessageWriter body;
    body.put_string(name.value);
    const auto reply = call("GetConnectionUnixProcessID", "s", body);
    if (!reply.has_value()) {
        return reply.error();
    }
    if (reply.value().type == MessageType::error_reply) {
        if (reply.value().error_name == "org.freedesktop.DBus.Error.NameHasNoOwner") {
            return Error{ErrorCode::ipc_peer_unauthorized};
        }
        return Error{ErrorCode::transport_io};
    }
    return reply_u32(reply.value());
}

aa::ipc::IncomingCall to_incoming_call(const ParsedMessage& message) {
    aa::ipc::WireType type = aa::ipc::WireType::other;
    switch (message.type) {
    case MessageType::method_call: type = aa::ipc::WireType::method_call; break;
    case MessageType::method_return: type = aa::ipc::WireType::method_return; break;
    case MessageType::error_reply: type = aa::ipc::WireType::error_reply; break;
    case MessageType::signal: type = aa::ipc::WireType::signal; break;
    }
    return aa::ipc::IncomingCall{BusName{message.sender}, type, message.path,
                                 message.interface_name, message.member, message.signature,
                                 message.body};
}

} // namespace aa::ipc::dbus_adapter
