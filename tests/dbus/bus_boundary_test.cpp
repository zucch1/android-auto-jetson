// SPDX-License-Identifier: GPL-3.0-or-later
// Task 21 call-dispatch boundary on a private bus (gate round 1, finding 5):
// real client method calls cross the actual bus, the daemon stamps the
// sender, and ControlDispatcher routes to ControlService authorization with
// that identity. RegisterConsumer/StartProjection/StopProjection, the pairing
// flow and introspection all run through the boundary; the caller never
// supplies its own identity.
#include <aa/ipc/BusPeerLookup.hpp>
#include <aa/ipc/Contract.hpp>
#include <aa/ipc/ControlBusClient.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/ipc/ControlDispatcher.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/VideoSettings.hpp>
#include <aa/ipc/DayNightSettings.hpp>
#include <aa/ipc/RuntimeSettings.hpp>
#include <aa/ipc/DisplaySettings.hpp>
#include <aa/ipc/LiveApply.hpp>
#include <aa/config/VideoProfiles.hpp>

#include "../../src/ipc/dbus_adapter/BusConnection.hpp"
#include "../../src/ipc/dbus_adapter/BusIo.hpp"
#include "fakes.hpp"
#include "../trust/syscall_faults.hpp"
#include "../../src/ipc/dbus_adapter/DropDiagnostic.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <span>
#include <thread>
#include <utility>
#include <pthread.h>
#include <sys/socket.h>

#include <unistd.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace {

using aa::ErrorCode;
using aa::ipc::BusName;
using aa::ipc::BusPeerLookup;
using aa::ipc::ControlDispatcher;
using aa::ipc::ControlService;
using aa::ipc::ControlServiceConfig;
using aa::ipc::ControlServiceDeps;
using aa::ipc::ProjectionState;
namespace bus = aa::ipc::dbus_adapter;

constexpr const char* kReceiverName = "org.custom.AndroidAutoReceiver";
constexpr const char* kReceiverPath = "/org/custom/AndroidAutoReceiver";
constexpr const char* kConsumerName = "org.custom.AndroidAutoReceiverTest.Consumer";

struct BoundaryBus final {
    std::optional<bus::BusConnection> server{};
    std::optional<bus::BusConnection> client{};
    BusPeerLookup lookup{};
    aa::ipc::test::RecordingEventSink events{};
    aa::ipc::test::SequencePairingIds ids{};
    aa::ipc::test::RecordingPhoneDirectory phones{};
    std::unique_ptr<ControlService> service{};
    std::unique_ptr<ControlDispatcher> dispatcher{};

    void start() {
        auto server_conn = bus::BusConnection::connect_session();
        auto client_conn = bus::BusConnection::connect_session();
        ASSERT_TRUE(server_conn.has_value());
        ASSERT_TRUE(client_conn.has_value());
        server = std::move(server_conn.value());
        client = std::move(client_conn.value());
        ASSERT_TRUE(server->request_name(BusName{kReceiverName}).has_value());
        ASSERT_TRUE(client->request_name(BusName{kConsumerName}).has_value());
        ASSERT_TRUE(lookup.connected());
        service = std::make_unique<ControlService>(
            ControlServiceConfig{static_cast<std::uint32_t>(::getuid())},
            ControlServiceDeps{lookup, events, ids, phones});
        dispatcher = std::make_unique<ControlDispatcher>(*service);
    }
};

[[nodiscard]] aa::core::Result<bus::ParsedMessage> round_trip(BoundaryBus& bus_state,
                                                              std::string_view interface_name,
                                                              std::string_view member,
                                                              const bus::MessageWriter& body_writer) {
    bus::MessageWriter call = body_writer;
    call.destination(kReceiverName).path(kReceiverPath).interface_name(interface_name).member(member);
    const auto serial = bus_state.client->send_message(bus::MessageType::method_call, call);
    if (!serial.has_value()) {
        return serial.error();
    }
    auto incoming = bus_state.server->read_message();
    if (!incoming.has_value()) {
        return incoming.error();
    }
    const auto call_view = bus::to_incoming_call(incoming.value());
    const auto reply = bus_state.dispatcher->handle(call_view);
    if (!reply.has_value()) {
        return aa::Error{aa::ErrorCode::ipc_malformed_request};
    }
    const auto sent =
        bus_state.server->send_reply(incoming.value().serial, call_view.sender, *reply);
    if (!sent.has_value()) {
        return sent.error();
    }
    return bus_state.client->await_reply(serial.value(), bus_state.server->unique_name());
}

[[nodiscard]] std::uint64_t parse_u64(const bus::ParsedMessage& message) {
    bus::Cursor cursor(message.body);
    const auto value = cursor.read_u64();
    return value.has_value() ? value.value() : 0;
}

[[nodiscard]] std::string parse_string(const bus::ParsedMessage& message) {
    bus::Cursor cursor(message.body);
    auto value = cursor.read_string();
    return value.has_value() ? value.value() : std::string{};
}

[[nodiscard]] bus::MessageWriter oversized_ping() {
    bus::MessageWriter writer;
    writer.destination(kReceiverName)
        .path(kReceiverPath)
        .interface_name("org.custom.AndroidAutoReceiver1")
        .member("Ping")
        .body_signature("s")
        .put_string(std::string(70U * 1024U, 'x'));
    return writer;
}

void pad_to(std::vector<std::uint8_t>& bytes, std::size_t boundary) {
    while (bytes.size() % boundary != 0) {
        bytes.push_back(0);
    }
}

void append_be32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void append_be_string_field(std::vector<std::uint8_t>& fields, std::uint8_t code,
                            std::string_view variant_type, std::string_view value) {
    pad_to(fields, 8);
    fields.push_back(code);
    fields.push_back(1);
    fields.push_back(static_cast<std::uint8_t>(variant_type.front()));
    fields.push_back(0);
    pad_to(fields, 4);
    append_be32(fields, static_cast<std::uint32_t>(value.size()));
    fields.insert(fields.end(), value.begin(), value.end());
    fields.push_back(0);
}

// A complete big-endian method call, assembled independently of MessageWriter
// so the daemon and receiver both see genuine big-endian framing and fields.
[[nodiscard]] std::vector<std::uint8_t> big_endian_ping(std::uint32_t serial) {
    std::vector<std::uint8_t> fields;
    append_be_string_field(fields, 1, "o", kReceiverPath);
    append_be_string_field(fields, 2, "s", "org.custom.AndroidAutoReceiver1");
    append_be_string_field(fields, 3, "s", "Ping");
    append_be_string_field(fields, 6, "s", kReceiverName);
    std::vector<std::uint8_t> bytes{'B', 1, 0, 1};
    append_be32(bytes, 0);
    append_be32(bytes, serial);
    append_be32(bytes, static_cast<std::uint32_t>(fields.size()));
    bytes.insert(bytes.end(), fields.begin(), fields.end());
    pad_to(bytes, 8);
    return bytes;
}

TEST(BusBoundary, RealCallsDispatchThroughBoundaryWithDaemonStampedIdentity) {
    // Given: a receiver name owned by the server and a consumer name owned by
    // the client, with production authorization on the real peer credentials.
    BoundaryBus bus_state;
    bus_state.start();

    // When: the full control flow crosses the bus as real method calls.
    bus::MessageWriter register_body;
    register_body.body_signature("s").put_string(kConsumerName);
    const auto registered =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "RegisterConsumer", register_body);
    ASSERT_TRUE(registered.has_value()) << "registration must pass real uid/ownership checks";
    ASSERT_EQ(registered.value().type, bus::MessageType::method_return);
    ASSERT_EQ(registered.value().signature, "t");
    const auto consumer_id = parse_u64(registered.value());
    EXPECT_NE(consumer_id, 0U);

    bus::MessageWriter empty;
    empty.body_signature("");
    ASSERT_TRUE(round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "StartProjection", empty)
                    .has_value());
    const auto state =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "GetState", empty);
    ASSERT_TRUE(state.has_value());
    ASSERT_EQ(state.value().signature, "st");
    bus::Cursor state_cursor(state.value().body);
    const auto projection = state_cursor.read_string();
    const auto state_id = state_cursor.read_u64();
    ASSERT_TRUE(projection.has_value());
    EXPECT_EQ(projection.value(), "projecting");
    ASSERT_TRUE(state_id.has_value());
    EXPECT_EQ(state_id.value(), consumer_id);

    const auto request =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "RequestAddPhone", empty);
    ASSERT_TRUE(request.has_value());
    ASSERT_EQ(request.value().signature, "t");
    const auto request_id = parse_u64(request.value());
    EXPECT_NE(request_id, 0U);
    EXPECT_FALSE(bus_state.service->pairing_window_open());

    bus::MessageWriter confirm_body;
    confirm_body.body_signature("t").put_u64(request_id);
    ASSERT_TRUE(
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "ConfirmPhonePairing", confirm_body)
            .has_value());

    ASSERT_TRUE(round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "StopProjection", empty)
                    .has_value());

    bus::MessageWriter introspect_body;
    introspect_body.body_signature("");
    const auto introspect =
        round_trip(bus_state, "org.freedesktop.DBus.Introspectable", "Introspect", introspect_body);
    ASSERT_TRUE(introspect.has_value());
    ASSERT_EQ(introspect.value().signature, "s");

    // Then: the pairing window only opened via the confirmed request and the
    // runtime introspection equals the checked schema bytes.
    EXPECT_TRUE(bus_state.service->pairing_window_open());
    EXPECT_EQ(parse_string(introspect.value()), aa::ipc::introspection_xml());
    EXPECT_EQ(bus_state.service->state().projection, ProjectionState::stopped);
}

TEST(BusBoundary, UnauthorizedCallerIsRejectedThroughTheBoundary) {
    // Given: a registered consumer (first client) and a second same-UID
    // connection that owns no consumer name.
    BoundaryBus bus_state;
    bus_state.start();
    bus::MessageWriter register_body;
    register_body.body_signature("s").put_string(kConsumerName);
    ASSERT_TRUE(
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "RegisterConsumer", register_body)
            .has_value());
    auto intruder = bus::BusConnection::connect_session();
    ASSERT_TRUE(intruder.has_value());

    // When: the intruder drives control and pairing calls.
    bus::MessageWriter empty;
    empty.body_signature("");
    bus::MessageWriter call = empty;
    call.destination(kReceiverName)
        .path(kReceiverPath)
        .interface_name("org.custom.AndroidAutoReceiver1")
        .member("StartProjection");
    const auto serial = intruder.value().send_message(bus::MessageType::method_call, call);
    ASSERT_TRUE(serial.has_value());
    auto incoming = bus_state.server->read_message();
    ASSERT_TRUE(incoming.has_value());
    const auto call_view = bus::to_incoming_call(incoming.value());
    ASSERT_EQ(call_view.sender, intruder.value().unique_name());
    const auto reply = bus_state.dispatcher->handle(call_view);
    ASSERT_TRUE(reply.has_value());
    ASSERT_TRUE(bus_state.server
                    ->send_reply(incoming.value().serial, call_view.sender, *reply)
                    .has_value());
    const auto answer = intruder.value().await_reply(serial.value(), bus_state.server->unique_name());

    // Then: the daemon-stamped intruder identity is rejected by authorization.
    ASSERT_TRUE(answer.has_value());
    EXPECT_EQ(answer.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(answer.value().error_name, "org.custom.AndroidAutoReceiver1.Error.PeerUnauthorized");
}

TEST(BusBoundary, UnknownContractMajorIsRejectedThroughTheBoundary) {
    // Given: a running receiver boundary.
    BoundaryBus bus_state;
    bus_state.start();

    // When: a real call arrives on the v2 interface name.
    bus::MessageWriter empty;
    empty.body_signature("");
    bus::MessageWriter call = empty;
    call.destination(kReceiverName)
        .path(kReceiverPath)
        .interface_name("org.custom.AndroidAutoReceiver2")
        .member("StartProjection");
    const auto serial = bus_state.client->send_message(bus::MessageType::method_call, call);
    ASSERT_TRUE(serial.has_value());
    auto incoming = bus_state.server->read_message();
    ASSERT_TRUE(incoming.has_value());
    const auto call_view = bus::to_incoming_call(incoming.value());
    const auto reply = bus_state.dispatcher->handle(call_view);
    ASSERT_TRUE(reply.has_value());
    ASSERT_TRUE(bus_state.server
                    ->send_reply(incoming.value().serial, call_view.sender, *reply)
                    .has_value());
    const auto answer =
        bus_state.client->await_reply(serial.value(), bus_state.server->unique_name());

    // Then: the unknown major is rejected with the typed error name.
    ASSERT_TRUE(answer.has_value());
    EXPECT_EQ(answer.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(answer.value().error_name,
              "org.custom.AndroidAutoReceiver1.Error.UnsupportedContractMajor");
}

TEST(BusBoundary, SignalWithControlMemberCannotChangeState) {
    // Given: a running receiver boundary with the consumer registered FIRST,
    // so the drop runs against an established session.
    BoundaryBus bus_state;
    bus_state.start();
    bus::MessageWriter register_body;
    register_body.body_signature("s").put_string(kConsumerName);
    const auto registered =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "RegisterConsumer", register_body);
    ASSERT_TRUE(registered.has_value());
    ASSERT_EQ(registered.value().type, bus::MessageType::method_return);
    // The identity issued at registration. A successful StartProjection alone would also
    // pass if the rejected traffic had swapped in a different consumer on this connection.
    const auto original_consumer = bus_state.service->state().consumer;
    ASSERT_NE(original_consumer, aa::core::ConsumerId{});

    // When: a SIGNAL (not a method call) carries the StartProjection member on
    // the real contract interface and object path.
    bus::MessageWriter signal;
    signal.destination(kReceiverName)
        .path(kReceiverPath)
        .interface_name("org.custom.AndroidAutoReceiver1")
        .member("StartProjection")
        .body_signature("");
    const auto serial = bus_state.client->send_message(bus::MessageType::signal, signal);
    ASSERT_TRUE(serial.has_value());
    auto incoming = bus_state.server->read_message();
    ASSERT_TRUE(incoming.has_value());
    const auto call_view = bus::to_incoming_call(incoming.value());
    const auto reply = bus_state.dispatcher->handle(call_view);
    const auto answer =
        bus_state.client->await_reply(serial.value(), bus_state.server->unique_name());

    // Then: the signal is dropped unexecuted — no reply, no dispatch, and the
    // projection state is untouched.
    EXPECT_FALSE(reply.has_value());
    EXPECT_FALSE(answer.has_value());
    EXPECT_EQ(bus_state.service->state().projection, ProjectionState::stopped);

    // And: the drop leaves the transport synchronized — a subsequent Ping
    // round-trips to normal completion and does not wedge the connection.
    bus::MessageWriter ping_body;
    ping_body.body_signature("");
    const auto ping =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "Ping", ping_body);
    ASSERT_TRUE(ping.has_value());
    ASSERT_EQ(ping.value().type, bus::MessageType::method_return);
    ASSERT_EQ(ping.value().signature, "t");
    bus::Cursor ping_cursor(ping.value().body);
    const auto ping_payload = ping_cursor.read_u64();
    ASSERT_TRUE(ping_payload.has_value());
    EXPECT_TRUE(ping_cursor.done());

    // And: the original consumer registration is preserved and still holds authority.
    EXPECT_EQ(bus_state.service->state().consumer, original_consumer);
    bus::MessageWriter empty;
    empty.body_signature("");
    const auto start =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "StartProjection", empty);
    ASSERT_TRUE(start.has_value());
    EXPECT_EQ(start.value().type, bus::MessageType::method_return);
    EXPECT_EQ(bus_state.service->state().projection, ProjectionState::projecting);

    const auto stop =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "StopProjection", empty);
    ASSERT_TRUE(stop.has_value());
    EXPECT_EQ(stop.value().type, bus::MessageType::method_return);
    EXPECT_EQ(bus_state.service->state().projection, ProjectionState::stopped);
}

TEST(BusBoundary, WrongPathMethodCallCannotChangeState) {
    // Given: a running receiver boundary with the consumer registered FIRST,
    // so the rejection runs against an established session.
    BoundaryBus bus_state;
    bus_state.start();
    bus::MessageWriter register_body;
    register_body.body_signature("s").put_string(kConsumerName);
    const auto registered =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "RegisterConsumer", register_body);
    ASSERT_TRUE(registered.has_value());
    ASSERT_EQ(registered.value().type, bus::MessageType::method_return);
    // The identity issued at registration. A successful StartProjection alone would also
    // pass if the rejected traffic had swapped in a different consumer on this connection.
    const auto original_consumer = bus_state.service->state().consumer;
    ASSERT_NE(original_consumer, aa::core::ConsumerId{});

    // When: a real method call names StartProjection on a foreign object path.
    bus::MessageWriter call;
    call.destination(kReceiverName)
        .path("/org/custom/NotReceiver")
        .interface_name("org.custom.AndroidAutoReceiver1")
        .member("StartProjection")
        .body_signature("");
    const auto serial = bus_state.client->send_message(bus::MessageType::method_call, call);
    ASSERT_TRUE(serial.has_value());
    auto incoming = bus_state.server->read_message();
    ASSERT_TRUE(incoming.has_value());
    const auto call_view = bus::to_incoming_call(incoming.value());
    const auto reply = bus_state.dispatcher->handle(call_view);
    ASSERT_TRUE(reply.has_value());
    ASSERT_TRUE(bus_state.server
                    ->send_reply(incoming.value().serial, call_view.sender, *reply)
                    .has_value());
    const auto answer =
        bus_state.client->await_reply(serial.value(), bus_state.server->unique_name());

    // Then: the path gate answers with the typed UnknownObject rejection and
    // projection never starts.
    ASSERT_TRUE(answer.has_value());
    EXPECT_EQ(answer.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(answer.value().error_name, "org.freedesktop.DBus.Error.UnknownObject");
    EXPECT_EQ(bus_state.service->state().projection, ProjectionState::stopped);

    // And: the rejection leaves the transport synchronized — a subsequent
    // Ping round-trips to normal completion and does not wedge the connection.
    bus::MessageWriter ping_body;
    ping_body.body_signature("");
    const auto ping =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "Ping", ping_body);
    ASSERT_TRUE(ping.has_value());
    ASSERT_EQ(ping.value().type, bus::MessageType::method_return);
    ASSERT_EQ(ping.value().signature, "t");
    bus::Cursor ping_cursor(ping.value().body);
    const auto ping_payload = ping_cursor.read_u64();
    ASSERT_TRUE(ping_payload.has_value());
    EXPECT_TRUE(ping_cursor.done());

    // And: the original consumer registration is preserved and still holds authority.
    EXPECT_EQ(bus_state.service->state().consumer, original_consumer);
    bus::MessageWriter empty;
    empty.body_signature("");
    const auto start =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "StartProjection", empty);
    ASSERT_TRUE(start.has_value());
    EXPECT_EQ(start.value().type, bus::MessageType::method_return);
    EXPECT_EQ(bus_state.service->state().projection, ProjectionState::projecting);

    const auto stop =
        round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "StopProjection", empty);
    ASSERT_TRUE(stop.has_value());
    EXPECT_EQ(stop.value().type, bus::MessageType::method_return);
    EXPECT_EQ(bus_state.service->state().projection, ProjectionState::stopped);
}

TEST(BusBoundary, PropertiesGetUsesVariantWireEncoding) {
    // Given: a running receiver boundary and a real Properties.Get call.
    BoundaryBus bus_state;
    bus_state.start();
    bus::MessageWriter get_body;
    get_body.body_signature("ss")
        .put_string("org.custom.AndroidAutoReceiver1")
        .put_string("ContractSemVer");

    // When: the call crosses the real bus and the reply comes back.
    const auto reply =
        round_trip(bus_state, "org.freedesktop.DBus.Properties", "Get", get_body);

    // Then: the reply marshals as "v" containing "s" with the SemVer value,
    // byte-for-byte the spec layout (independent of the project writer).
    ASSERT_TRUE(reply.has_value());
    ASSERT_EQ(reply.value().type, bus::MessageType::method_return);
    ASSERT_EQ(reply.value().signature, "v");
    const std::vector<std::uint8_t> expected{0x01, 0x73, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00,
                                             0x31, 0x2e, 0x32, 0x38, 0x2e, 0x30, 0x00};
    EXPECT_EQ(reply.value().body, expected);
    bus::Cursor cursor(reply.value().body);
    const auto contained = cursor.read_signature();
    const auto value = cursor.read_string();
    ASSERT_TRUE(contained.has_value());
    EXPECT_EQ(contained.value(), "s");
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(value.value(), "1.28.0");
    EXPECT_TRUE(cursor.done());
}

TEST(BusBoundary, PropertiesGetAllUsesVariantDictionaryEncoding) {
    // Given: a running receiver boundary and a real Properties.GetAll call.
    BoundaryBus bus_state;
    bus_state.start();
    bus::MessageWriter get_all_body;
    get_all_body.body_signature("s").put_string("org.custom.AndroidAutoReceiver1");

    // When: the call crosses the real bus and the reply comes back.
    const auto reply =
        round_trip(bus_state, "org.freedesktop.DBus.Properties", "GetAll", get_all_body);

    // Then: the reply marshals as a{sv} with the exact array length (excluding
    // the gap before the first entry), 8-aligned dict entry, string key and
    // string-variant value — byte-for-byte the spec layout.
    ASSERT_TRUE(reply.has_value());
    ASSERT_EQ(reply.value().type, bus::MessageType::method_return);
    ASSERT_EQ(reply.value().signature, "a{sv}");
    const std::vector<std::uint8_t> expected{
        0x23, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x00, 0x00, 0x43,
        0x6f, 0x6e, 0x74, 0x72, 0x61, 0x63, 0x74, 0x53, 0x65, 0x6d, 0x56, 0x65, 0x72,
        0x00, 0x01, 0x73, 0x00, 0x00, 0x00, 0x06, 0x00, 0x00, 0x00, 0x31, 0x2e, 0x32,
        0x38, 0x2e, 0x30, 0x00};
    EXPECT_EQ(reply.value().body, expected);
    bus::Cursor cursor(reply.value().body);
    const auto array_length = cursor.read_u32();
    ASSERT_TRUE(array_length.has_value());
    EXPECT_EQ(array_length.value(), 35U);
    EXPECT_EQ(cursor.position(), 4U);
    ASSERT_TRUE(cursor.align(8).has_value());
    EXPECT_EQ(cursor.position(), 8U);
    const auto key = cursor.read_string();
    ASSERT_TRUE(key.has_value());
    EXPECT_EQ(key.value(), "ContractSemVer");
    const auto contained = cursor.read_signature();
    ASSERT_TRUE(contained.has_value());
    EXPECT_EQ(contained.value(), "s");
    const auto value = cursor.read_string();
    ASSERT_TRUE(value.has_value());
    EXPECT_EQ(value.value(), "1.28.0");
    EXPECT_TRUE(cursor.done());
}

TEST(BusBoundary, PropertiesSetReturnsPropertyReadOnly) {
    // Given: a running receiver boundary and a well-formed Properties.Set call.
    BoundaryBus bus_state;
    bus_state.start();
    bus::MessageWriter set_body;
    set_body.body_signature("ssv")
        .put_string("org.custom.AndroidAutoReceiver1")
        .put_string("ContractSemVer")
        .put_string_variant("2.0.0");

    // When: the set attempt crosses the real bus.
    const auto reply =
        round_trip(bus_state, "org.freedesktop.DBus.Properties", "Set", set_body);

    // Then: the reply is an actual error message with the exact read-only
    // error name.
    ASSERT_TRUE(reply.has_value());
    EXPECT_EQ(reply.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(reply.value().error_name, "org.freedesktop.DBus.Error.PropertyReadOnly");
    EXPECT_EQ(bus_state.service->capabilities().at("contract.semver"), "1.28.0");
}

TEST(BusBoundary, OversizeCallIsDrainedAndTheNextCallSurvives) {
    // Given: a real daemon willing to forward a call beyond the receiver's
    // deliberately smaller 64 KiB control-contract maximum.
    BoundaryBus bus_state;
    bus_state.start();
    const bus::MessageWriter oversized = oversized_ping();

    // When: the 70 KiB call is followed by an ordinary valid call.
    const auto sent = bus_state.client->send_message(bus::MessageType::method_call, oversized);
    ASSERT_TRUE(sent.has_value());
    const auto dropped = bus_state.server->read_message();

    // Then: the complete oversize frame is discarded as a distinct non-fatal
    // result, counted for diagnostics, and the stream starts at the next head.
    ASSERT_FALSE(dropped.has_value());
    EXPECT_EQ(dropped.error().code(), ErrorCode::transport_message_dropped);
    EXPECT_EQ(bus_state.server->dropped_messages(), 1U);
    EXPECT_GE(bus_state.server->native_handle(), 0);
    bus::MessageWriter ping_body;
    ping_body.body_signature("");
    const auto ping = round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "Ping", ping_body);
    ASSERT_TRUE(ping.has_value());
    EXPECT_EQ(ping.value().type, bus::MessageType::method_return);
    EXPECT_EQ(ping.value().signature, "t");
}

TEST(BusBoundary, OversizeDropDoesNotStopTheControlService) {
    // Given: the production session-bus service rather than a manual dispatch
    // loop, so the caller's non-fatal handling is exercised too.
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones});
    ASSERT_TRUE(service.has_value());
    auto client = bus::BusConnection::connect_session();
    ASSERT_TRUE(client.has_value());
    const auto oversized = client.value().send_message(bus::MessageType::method_call, oversized_ping());
    ASSERT_TRUE(oversized.has_value());

    // When/Then: a drop is a successful zero-dispatch cycle, not service loss.
    const auto dropped = service.value().cycle(aa::core::Milliseconds{1000});
    ASSERT_TRUE(dropped.has_value());
    EXPECT_EQ(dropped.value(), 0U);
    EXPECT_FALSE(service.value().closed());

    // And: the next valid call is dispatched and answered normally.
    bus::MessageWriter ping;
    ping.destination(kReceiverName)
        .path(kReceiverPath)
        .interface_name("org.custom.AndroidAutoReceiver1")
        .member("Ping")
        .body_signature("");
    const auto sent = client.value().send_message(bus::MessageType::method_call, ping);
    ASSERT_TRUE(sent.has_value());
    const auto dispatched = service.value().cycle(aa::core::Milliseconds{1000});
    ASSERT_TRUE(dispatched.has_value());
    EXPECT_EQ(dispatched.value(), 1U);
    const auto reply = client.value().await_reply(sent.value(), service.value().unique_name());
    ASSERT_TRUE(reply.has_value());
    EXPECT_EQ(reply.value().type, bus::MessageType::method_return);
    EXPECT_EQ(reply.value().signature, "t");
}

TEST(BusBoundary, BigEndianCallIsDrainedAndTheNextCallSurvives) {
    // Given: a syntactically valid big-endian call accepted by the real bus.
    BoundaryBus bus_state;
    bus_state.start();
    const auto bytes = big_endian_ping(1000);
    const auto frame = bus::inspect_frame(bytes);
    ASSERT_TRUE(frame.has_value());
    ASSERT_EQ(frame.value().total_bytes, bytes.size());
    ASSERT_FALSE(frame.value().little_endian);

    // When: it precedes a little-endian call on the same client connection.
    const auto sent = bus::bus_io::write_full(bus_state.client->native_handle(), bytes);
    ASSERT_TRUE(sent.has_value());
    const auto dropped = bus_state.server->read_message();

    // Then: byte-order-aware framing drains exactly one message. The strict
    // little-endian value parser need not grow a second decoding mode.
    ASSERT_FALSE(dropped.has_value());
    EXPECT_EQ(dropped.error().code(), ErrorCode::transport_message_dropped);
    EXPECT_EQ(bus_state.server->dropped_messages(), 1U);
    bus::MessageWriter ping_body;
    ping_body.body_signature("");
    const auto ping = round_trip(bus_state, "org.custom.AndroidAutoReceiver1", "Ping", ping_body);
    ASSERT_TRUE(ping.has_value());
    EXPECT_EQ(ping.value().type, bus::MessageType::method_return);
    EXPECT_EQ(ping.value().signature, "t");
}


TEST(BusBoundary, DropDiagnosticsAggregateAtMostOncePerInterval) {
    bus::DropDiagnostic throttle;
    const bus::DropDiagnostic::Clock::time_point start{};
    EXPECT_EQ(throttle.record(start), 1U);
    for (int i = 0; i < 1000; ++i) {
        EXPECT_FALSE(throttle.record(start + std::chrono::seconds(9)));
    }
    EXPECT_EQ(throttle.record(start + std::chrono::seconds(10)), 1001U);
    EXPECT_FALSE(throttle.record(start + std::chrono::seconds(10)));
    EXPECT_EQ(throttle.record(start + std::chrono::seconds(20)), 2U);
    EXPECT_EQ(throttle.record(start + std::chrono::seconds(100)), 1U);
}

TEST(BusBoundary, RuntimeProjectionControlsRoundTripOverRealSessionBus) {
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    aa::ipc::ProjectionPolicy policy{};
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, &policy});
    ASSERT_TRUE(service);
    std::jthread server_thread([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);
    auto caps = client.value().get_capabilities();
    ASSERT_TRUE(caps);
    EXPECT_EQ(caps.value().at("transport.control"), "true");
    EXPECT_FALSE(client.value().set_projection_mode("projection_ready"));

    const auto registered = client.value().register_consumer(BusName{kConsumerName});
    ASSERT_TRUE(registered);
    ASSERT_TRUE(client.value().set_transport_enabled("wired", false));
    ASSERT_TRUE(client.value().set_projection_mode("projection_ready"));
    ASSERT_TRUE(client.value().start_projection());

    auto standby = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(standby);
    const auto denied = standby.value().set_transport_enabled("wireless", false);
    ASSERT_FALSE(denied);
    EXPECT_EQ(denied.error().code(), ErrorCode::ipc_peer_unauthorized);

    ASSERT_TRUE(client.value().set_transport_enabled("wireless", false));
    const auto state = client.value().get_state();
    ASSERT_TRUE(state);
    EXPECT_EQ(state.value().consumer, registered.value());
    EXPECT_EQ(state.value().projection, aa::ipc::ProjectionState::stopped);
    caps = client.value().get_capabilities();
    ASSERT_TRUE(caps);
    EXPECT_EQ(caps.value().at("projection.mode.current"), "projection_ready");
    EXPECT_EQ(caps.value().at("transport.wired.enabled"), "false");
    EXPECT_EQ(caps.value().at("transport.wireless.enabled"), "false");
}

TEST(BusBoundary, FailedProjectionStartReportsIoErrorAndCanRetry) {
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    aa::ipc::ProjectionPolicy policy{};
    bool drain_failed = false;
    policy.before_start_projection = [&]() -> aa::core::Result<void> {
        if (std::exchange(drain_failed, true)) return {};
        return aa::Error{ErrorCode::transport_io};
    };
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, &policy});
    ASSERT_TRUE(service);
    std::jthread server_thread([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    ASSERT_TRUE(client.value().set_projection_mode("projection_ready"));

    const auto first = client.value().start_projection();
    ASSERT_FALSE(first);
    EXPECT_EQ(first.error().code(), ErrorCode::transport_io);
    const auto stopped = client.value().get_state();
    ASSERT_TRUE(stopped);
    EXPECT_EQ(stopped.value().projection, ProjectionState::stopped);
    ASSERT_TRUE(client.value().start_projection());
    const auto started = client.value().get_state();
    ASSERT_TRUE(started);
    EXPECT_EQ(started.value().projection, ProjectionState::projecting);
}

TEST(BusBoundary, ListPhonesAndPairingOutcomeRoundTripOverRealSessionBus) {
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    phones.listed_phones = std::vector<std::map<std::string, std::string>>{
        {{"phone_id", "1"},
         {"label", "id-0123456789abcdef"},
         {"transport", "wired"},
         {"strength", "serial-backed"}},
        {{"phone_id", "4"},
         {"label", "id-fedcba9876543210"},
         {"transport", "wireless"},
         {"strength", "bond-backed"}},
    };
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones});
    ASSERT_TRUE(service.has_value());

    std::jthread server_thread([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            const auto step = service.value().cycle(aa::core::Milliseconds{10});
            if (!step.has_value()) {
                break;
            }
        }
    });

    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client.has_value());

    const auto caps = client.value().get_capabilities();
    ASSERT_TRUE(caps.has_value());
    EXPECT_EQ(caps.value().at("contract.semver"), "1.28.0");
    EXPECT_EQ(caps.value().at("phones.list"), "true");
    EXPECT_EQ(caps.value().at("pairing.outcomes"), "true");

    // Unregistered consumer is rejected over real D-Bus.
    const auto denied = client.value().list_phones();
    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code(), ErrorCode::ipc_consumer_rejected);

    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}).has_value());
    const auto listed = client.value().list_phones();
    ASSERT_TRUE(listed.has_value());
    ASSERT_EQ(listed.value().size(), 2U);
    EXPECT_EQ(listed.value()[0].at("phone_id"), "1");
    EXPECT_EQ(listed.value()[0].at("transport"), "wired");
    EXPECT_EQ(listed.value()[1].at("phone_id"), "4");
    EXPECT_EQ(listed.value()[1].at("transport"), "wireless");

    const auto req = client.value().request_add_phone();
    ASSERT_TRUE(req.has_value());
    const auto pending = client.value().pairing_outcome(req.value());
    ASSERT_TRUE(pending.has_value());
    EXPECT_EQ(pending.value(), "pending");

    ASSERT_TRUE(client.value().confirm_phone_pairing(req.value()).has_value());
    const auto approved = client.value().pairing_outcome(req.value());
    ASSERT_TRUE(approved.has_value());
    EXPECT_EQ(approved.value(), "approved");

    // Drain with a zero timeout only, as the reference display's pump does:
    // a non-blocking wait must still read signals waiting on the socket.
    bool saw_completed = false;
    const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{2};
    while (!saw_completed && std::chrono::steady_clock::now() < drain_deadline) {
        const auto sig = client.value().wait_signal(aa::core::Milliseconds{0});
        if (!sig.has_value()) {
            ASSERT_EQ(sig.error().code(), ErrorCode::timeout);
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
            continue;
        }
        if (sig.value().member == "PairingCompleted" && sig.value().request == req.value()) {
            EXPECT_EQ(sig.value().outcome, "approved");
            saw_completed = true;
        }
    }
    EXPECT_TRUE(saw_completed);

    ASSERT_TRUE(client.value().unregister_consumer().has_value());
    server_thread.request_stop();
    server_thread.join();
    service.value().close();
}

// A low-level owner of the contract name and a separate subscribed client. The
// owner only broadcasts; wait_signal() is the only call that reads them.
class SignalWait : public ::testing::Test {
protected:
    using Client = aa::ipc::ControlBusClient;
    std::optional<bus::BusConnection> owner;
    std::optional<Client> client;

    void start(Client::Signals signals = Client::Signals::subscribe, bool pin = true) {
        auto connected = bus::BusConnection::connect_session();
        ASSERT_TRUE(connected.has_value());
        owner.emplace(std::move(connected.value()));
        ASSERT_TRUE(owner->request_name(BusName{kReceiverName}).has_value());
        auto subscribed = Client::connect(signals);
        ASSERT_TRUE(subscribed.has_value());
        client.emplace(std::move(subscribed.value()));
        if (pin) {
            const auto resolved = client->receiver_owner();
            ASSERT_TRUE(resolved.has_value());
            ASSERT_TRUE(resolved.value().has_value());
            ASSERT_EQ(*resolved.value(), owner->unique_name());
        }
    }
    static bus::MessageWriter signal(std::string_view member) {
        bus::MessageWriter writer;
        writer.path(kReceiverPath).interface_name("org.custom.AndroidAutoReceiver1").member(member);
        return writer;
    }
    [[nodiscard]] static bool broadcast(bus::BusConnection& from, const bus::MessageWriter& message) {
        return from.send_message(bus::MessageType::signal, message).has_value();
    }
    [[nodiscard]] static bool broadcast_completed(bus::BusConnection& from, std::uint64_t request) {
        auto writer = signal("PairingCompleted");
        writer.body_signature("ts").put_u64(request).put_string("approved");
        return broadcast(from, writer);
    }
    // A daemon round trip: everything `from` sent before has been routed.
    [[nodiscard]] static bool routed(bus::BusConnection& from) {
        return from.name_has_owner(BusName{kReceiverName}).has_value();
    }
    // Zero-timeout waits only, as the reference display's pump makes.
    [[nodiscard]] std::optional<Client::ContractSignal> drain(int* calls = nullptr) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{2};
        while (std::chrono::steady_clock::now() < until) {
            if (calls != nullptr) ++*calls;
            auto received = client->wait_signal(aa::core::Milliseconds{0});
            if (received.has_value()) return received.value();
            if (received.error().code() != ErrorCode::timeout) return std::nullopt;
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return std::nullopt;
    }
};

TEST_F(SignalWait, ZeroTimeoutReadsASignalWaitingOnTheSocket) {
    start();
    const auto idle = client->wait_signal(aa::core::Milliseconds{0});
    ASSERT_FALSE(idle.has_value());
    ASSERT_EQ(idle.error().code(), ErrorCode::timeout);

    // No method call follows, so nothing can park the signal on the side.
    ASSERT_TRUE(broadcast_completed(*owner, 42));
    const auto received = drain();
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(received->member, "PairingCompleted");
    EXPECT_EQ(received->request, aa::core::PairingRequestId{42});
    EXPECT_EQ(received->outcome, "approved");
}

TEST_F(SignalWait, ZeroTimeoutExaminesABoundedNumberOfForeignFrames) {
    start();
    auto foreign = bus::BusConnection::connect_session();
    ASSERT_TRUE(foreign.has_value());
    // All of it is queued ahead of the owner's signal before the first wait.
    constexpr int kForeign = 200;
    for (int i = 0; i < kForeign; ++i) {
        ASSERT_TRUE(broadcast_completed(foreign.value(), 7));
    }
    ASSERT_TRUE(routed(foreign.value()));
    ASSERT_TRUE(broadcast_completed(*owner, 42));
    ASSERT_TRUE(routed(*owner));
    std::this_thread::sleep_for(std::chrono::milliseconds{100});

    int calls = 0;
    const auto received = drain(&calls);
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(received->request, aa::core::PairingRequestId{42});
    // 16 frames per call: the owner's signal cannot come earlier than this.
    EXPECT_GT(calls, kForeign / 16);
}

TEST_F(SignalWait, PairingResultsSubscriptionAdmitsOnlyTheOwnersPairingResults) {
    // Unpinned, so only the match rule can reject the foreign sender.
    start(Client::Signals::pairing_results, false);
    auto foreign = bus::BusConnection::connect_session();
    ASSERT_TRUE(foreign.has_value());
    ASSERT_TRUE(broadcast_completed(foreign.value(), 7));
    ASSERT_TRUE(routed(foreign.value()));
    auto opened = signal("PairingOpened");
    opened.body_signature("t").put_u64(41);
    ASSERT_TRUE(broadcast(*owner, opened));
    auto closed = signal("PairingClosed");
    closed.body_signature("t").put_u64(42);
    ASSERT_TRUE(broadcast(*owner, closed));
    ASSERT_TRUE(broadcast_completed(*owner, 42));

    const auto first = drain();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->member, "PairingClosed");
    EXPECT_EQ(first->request, aa::core::PairingRequestId{42});
    const auto second = drain();
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(second->member, "PairingCompleted");
    EXPECT_EQ(second->request, aa::core::PairingRequestId{42});
}

TEST_F(SignalWait, LongFiniteWaitOutlivesThePollCap) {
    start();
    // Past the 2 s poll cap, within the requested wait. Nothing else may wake
    // the wait: an interruption would restart the capped poll.
    bool sent = false;
    std::jthread sender{[&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{2200});
        sent = broadcast_completed(*owner, 42);
    }};
    const auto received = client->wait_signal(aa::core::Milliseconds{3000});
    sender.join();
    ASSERT_TRUE(sent);
    ASSERT_TRUE(received.has_value()) << aa::to_string(received.error().code());
    EXPECT_EQ(received.value().request, aa::core::PairingRequestId{42});
}

TEST_F(SignalWait, FiniteWaitSurvivesAnInterruption) {
    start();
    struct sigaction action{};
    struct sigaction previous{};
    action.sa_handler = [](int) {}; // no SA_RESTART: poll() returns EINTR
    ASSERT_EQ(::sigaction(SIGUSR1, &action, &previous), 0);
    const auto waiting = ::pthread_self();
    bool sent = false;
    std::jthread sender{[&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        (void)::pthread_kill(waiting, SIGUSR1);
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        sent = broadcast_completed(*owner, 42);
    }};
    const auto received = client->wait_signal(aa::core::Milliseconds{1500});
    sender.join();
    ASSERT_EQ(::sigaction(SIGUSR1, &previous, nullptr), 0);
    ASSERT_TRUE(sent);
    ASSERT_TRUE(received.has_value()) << aa::to_string(received.error().code());
    EXPECT_EQ(received.value().request, aa::core::PairingRequestId{42});
}

TEST_F(SignalWait, FiniteWaitEndsAtItsDeadlineUnderForeignTraffic) {
    start();
    std::jthread flood{[](const std::stop_token& stop) {
        auto foreign = bus::BusConnection::connect_session();
        if (!foreign.has_value()) return;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{4};
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < until) {
            if (!broadcast_completed(foreign.value(), 7)) return;
        }
    }};
    const auto start_time = std::chrono::steady_clock::now();
    const auto expired = client->wait_signal(aa::core::Milliseconds{300});
    const auto elapsed = std::chrono::steady_clock::now() - start_time;
    flood.request_stop();
    flood.join();
    ASSERT_FALSE(expired.has_value());
    EXPECT_EQ(expired.error().code(), ErrorCode::timeout);
    EXPECT_GE(elapsed, std::chrono::milliseconds{300});
    EXPECT_LT(elapsed, std::chrono::milliseconds{2000});
}

// Interruptions every 100 ms must not restart the 2 s stall closure of a
// partial frame: a wait that outlives it fails as I/O at about 2 s.
TEST_F(SignalWait, InterruptedWaitClosesAStalledPartialFrameOnTime) {
    const auto sockets = [] {
        std::vector<int> found;
        for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
            std::error_code ignored;
            const auto target = std::filesystem::read_symlink(entry.path(), ignored).string();
            if (target.starts_with("socket:")) found.push_back(std::stoi(entry.path().filename()));
        }
        return found;
    };
    const auto before = sockets();
    auto connected = aa::ipc::ControlBusClient::connect(aa::ipc::ControlBusClient::Signals::ignore);
    ASSERT_TRUE(connected.has_value());
    auto& client = connected.value();
    int transport = -1;
    for (const int fd : sockets()) {
        if (std::find(before.begin(), before.end(), fd) == before.end()) {
            ASSERT_EQ(transport, -1) << "more than one new socket";
            transport = fd;
        }
    }
    ASSERT_GE(transport, 0);
    int pair[2]{};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    ASSERT_EQ(::dup2(pair[0], transport), transport);
    ::close(pair[0]);
    const int peer = pair[1];

    bus::MessageWriter ping;
    ping.path(kReceiverPath).member("Ping");
    const auto bytes = ping.build(bus::MessageType::signal, 42);
    ASSERT_TRUE(bus::bus_io::write_full(peer, std::span{bytes}.first(20)));

    struct sigaction action{};
    struct sigaction previous{};
    action.sa_handler = [](int) {}; // no SA_RESTART: poll() returns EINTR
    ASSERT_EQ(::sigaction(SIGUSR1, &action, &previous), 0);
    const auto waiting = ::pthread_self();
    std::jthread interrupter{[waiting](const std::stop_token& stop) {
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds{100});
            if (!stop.stop_requested()) (void)::pthread_kill(waiting, SIGUSR1);
        }
    }};
    const auto start_time = std::chrono::steady_clock::now();
    const auto result = client.wait_signal(aa::core::Milliseconds{5000});
    const auto elapsed = std::chrono::steady_clock::now() - start_time;
    interrupter.request_stop();
    interrupter.join();
    ASSERT_EQ(::sigaction(SIGUSR1, &previous, nullptr), 0);
    ::close(peer);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code(), ErrorCode::transport_io);
    EXPECT_LT(elapsed, std::chrono::milliseconds{bus::bus_io::kIoTimeoutMs + 500});
}

// Substitute only the authenticated connection's transport, leaving production
// read_message ownership/closure intact and avoiding daemon frame rewriting.
class SocketBoundary : public ::testing::Test {
protected:
    std::optional<bus::BusConnection> receiver;
    int peer{-1};
    void SetUp() override {
        auto connected = bus::BusConnection::connect_session();
        ASSERT_TRUE(connected.has_value());
        receiver.emplace(std::move(connected.value()));
        int sockets[2]{};
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets), 0);
        peer = sockets[1];
        ASSERT_EQ(::dup2(sockets[0], receiver->native_handle()), receiver->native_handle());
        ::close(sockets[0]);
    }
    void TearDown() override { if (peer >= 0) ::close(peer); }
    static std::vector<std::uint8_t> frame(std::size_t total) {
        bus::MessageWriter writer;
        writer.path(kReceiverPath).interface_name("org.custom.AndroidAutoReceiver1")
            .member("Ping").body_signature("s").put_string("x");
        auto bytes = writer.build(bus::MessageType::method_call, 42);
        const auto body = total - (bytes.size() - 6); // string length + x + NUL
        bytes.resize(total, 0);
        for (unsigned i = 0; i < 4; ++i) bytes[4 + i] = static_cast<std::uint8_t>((body >> (8U * i)) & 0xffU);
        return bytes;
    }
};

TEST_F(SocketBoundary, CapPlusOneDrainsExactlyAndParsesNextMessage) {
    const auto oversized = frame(bus::kMaxMessageBytes + 1);
    ASSERT_EQ(bus::inspect_frame(oversized).value().total_bytes, bus::kMaxMessageBytes + 1);
    bus::MessageWriter ping;
    ping.path(kReceiverPath).member("Ping");
    const auto valid = ping.build(bus::MessageType::method_call, 43);
    bool sent = false;
    std::jthread writer{[&] {
        sent = bus::bus_io::write_full(peer, oversized).has_value() &&
               bus::bus_io::write_full(peer, valid).has_value();
    }};
    const auto dropped = receiver->read_message();
    const auto next = receiver->read_message();
    writer.join();
    ASSERT_TRUE(sent);
    ASSERT_FALSE(dropped.has_value());
    EXPECT_EQ(dropped.error().code(), ErrorCode::transport_message_dropped);
    EXPECT_EQ(receiver->dropped_messages(), 1U);
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(next.value().serial, 43U);
    EXPECT_EQ(next.value().member, "Ping");
}

TEST_F(SocketBoundary, NameHasOwnerRejectsInvalidReplies) {
    struct Case {
        const char* signature;
        std::uint32_t value;
        bool trailing;
        bus::MessageType type;
        ErrorCode error;
    };
    constexpr Case cases[]{
        {"u", 1, false, bus::MessageType::method_return, ErrorCode::transport_io},
        {"b", 2, false, bus::MessageType::method_return, ErrorCode::transport_malformed_frame},
        {"b", 1, true, bus::MessageType::method_return, ErrorCode::transport_malformed_frame},
        {"b", 1, false, bus::MessageType::error_reply, ErrorCode::transport_io},
    };
    std::uint32_t serial = 2; // Hello used serial 1 before the socket was replaced.
    for (const auto& item : cases) {
        SCOPED_TRACE(serial);
        bus::MessageWriter reply;
        reply.interface_name("org.freedesktop.DBus")
            .destination(receiver->unique_name().value).reply_serial(serial)
            .body_signature(item.signature).put_u32(item.value);
        if (item.trailing) reply.put_u32(0);
        if (item.type == bus::MessageType::error_reply)
            reply.error_name("org.freedesktop.DBus.Error.Failed");
        auto bytes = reply.build(item.type, serial++);
        // The first header field is string-typed. Mark it as the daemon-only sender.
        ASSERT_EQ(bytes.at(16), static_cast<std::uint8_t>(bus::HeaderField::interface_name));
        bytes[16] = static_cast<std::uint8_t>(bus::HeaderField::sender);
        ASSERT_TRUE(bus::bus_io::write_full(peer, bytes));
        const auto result = receiver->name_has_owner(BusName{":1.99"});
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().code(), item.error);
    }
}

// The daemon may answer a batch in any order; every reply still counts.
TEST_F(SocketBoundary, AddMatchesAcceptsRepliesInAnyOrder) {
    // Hello used serial 1 before the socket was replaced, so the batch is 2..4.
    for (std::uint32_t serial = 4; serial >= 2; --serial) {
        bus::MessageWriter reply;
        reply.interface_name("org.freedesktop.DBus")
            .destination(receiver->unique_name().value).reply_serial(serial);
        auto bytes = reply.build(bus::MessageType::method_return, 100 + serial);
        // The first header field is string-typed. Mark it as the daemon-only sender.
        ASSERT_EQ(bytes.at(16), static_cast<std::uint8_t>(bus::HeaderField::interface_name));
        bytes[16] = static_cast<std::uint8_t>(bus::HeaderField::sender);
        ASSERT_TRUE(bus::bus_io::write_full(peer, bytes));
    }
    const std::array<std::string_view, 3> rules{"type='signal',member='A'", "type='signal',member='B'",
                                                "type='signal',member='C'"};
    const auto matched = receiver->add_matches(rules);
    ASSERT_TRUE(matched.has_value()) << aa::to_string(matched.error().code());
}

TEST_F(SocketBoundary, PeerClosingBeforeHeaderClosesConnection) {
    ::close(peer); peer = -1;
    const auto result = receiver->read_message();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code(), ErrorCode::transport_closed);
    EXPECT_EQ(receiver->native_handle(), -1);
}

TEST_F(SocketBoundary, ClosedConnectionFailsFastInsteadOfPollingMinusOne) {
    ::close(peer); peer = -1;
    ASSERT_FALSE(receiver->read_message().has_value());
    ASSERT_EQ(receiver->native_handle(), -1);
    // poll() ignores a negative descriptor, so without the guard each of these
    // would sleep for its whole deadline and report a timeout or I/O error.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    const auto start = std::chrono::steady_clock::now();
    const auto again = receiver->read_message();
    ASSERT_FALSE(again.has_value());
    EXPECT_EQ(again.error().code(), ErrorCode::transport_closed);
    std::array<std::uint8_t, 16> buffer{};
    const auto read = bus::bus_io::read_full(-1, buffer, until);
    ASSERT_FALSE(read.has_value());
    EXPECT_EQ(read.error().code(), ErrorCode::transport_closed);
    const auto wrote = bus::bus_io::write_full(-1, buffer, until);
    ASSERT_FALSE(wrote.has_value());
    EXPECT_EQ(wrote.error().code(), ErrorCode::transport_closed);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(200));
}

TEST_F(SocketBoundary, PeerClosingMidDrainClosesConnection) {
    const auto oversized = frame(1024 * 1024);
    ASSERT_TRUE(bus::bus_io::write_full(peer, std::span{oversized}.first(5000)));
    ::close(peer); peer = -1;
    const auto start = std::chrono::steady_clock::now();
    const auto result = receiver->read_message();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().code(), ErrorCode::transport_closed);
    EXPECT_EQ(receiver->native_handle(), -1);
    EXPECT_EQ(receiver->dropped_messages(), 0U);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
}

TEST_F(SocketBoundary, TricklingPeerCannotExtendDrainDeadline) {
    const auto oversized = frame(1024 * 1024);
    ASSERT_TRUE(bus::bus_io::write_full(peer, std::span{oversized}.first(16)));
    std::jthread trickle{[&](const std::stop_token& stop) {
        const std::array<std::uint8_t, 1024> chunk{};
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (!stop.stop_requested() && std::chrono::steady_clock::now() < until) {
            if (!bus::bus_io::write_full(peer, chunk, until)) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }};
    const auto start = std::chrono::steady_clock::now();
    receiver->deadline(start + std::chrono::milliseconds(100));
    const auto result = receiver->read_message();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    trickle.request_stop(); trickle.join();
    ASSERT_FALSE(result.has_value());
    EXPECT_TRUE(result.error().code() == ErrorCode::transport_io ||
                result.error().code() == ErrorCode::timeout);
    EXPECT_EQ(receiver->native_handle(), -1);
    EXPECT_EQ(receiver->dropped_messages(), 0U);
    EXPECT_GE(elapsed, std::chrono::milliseconds(50));
    EXPECT_LT(elapsed, std::chrono::milliseconds(400));
}

TEST_F(SocketBoundary, NonBlockingReadKeepsAPartialFrameAcrossCalls) {
    bus::MessageWriter large;
    large.path(kReceiverPath).member("Ping").body_signature("s").put_string(std::string(3000, 'x'));
    const auto bytes = large.build(bus::MessageType::method_call, 42);
    const auto all = std::span{bytes};
    const auto start = std::chrono::steady_clock::now();
    const auto idle = receiver->try_read_message();
    ASSERT_TRUE(idle.has_value());
    EXPECT_FALSE(idle.value().has_value());
    EXPECT_FALSE(receiver->frame_pending());
    // Stop inside the fixed header, then inside the body: neither may wait.
    ASSERT_TRUE(bus::bus_io::write_full(peer, all.first(7)));
    auto part = receiver->try_read_message();
    ASSERT_TRUE(part.has_value());
    EXPECT_FALSE(part.value().has_value());
    EXPECT_TRUE(receiver->frame_pending());
    ASSERT_TRUE(bus::bus_io::write_full(peer, all.subspan(7, 1000)));
    part = receiver->try_read_message();
    ASSERT_TRUE(part.has_value());
    EXPECT_FALSE(part.value().has_value());
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(500));
    EXPECT_GE(receiver->native_handle(), 0);

    // The rest arrives with a second frame behind it.
    bus::MessageWriter ping;
    ping.path(kReceiverPath).member("Ping");
    const auto valid = ping.build(bus::MessageType::method_call, 43);
    ASSERT_TRUE(bus::bus_io::write_full(peer, all.subspan(1007)));
    ASSERT_TRUE(bus::bus_io::write_full(peer, valid));
    const auto whole = receiver->try_read_message();
    ASSERT_TRUE(whole.has_value());
    ASSERT_TRUE(whole.value().has_value());
    EXPECT_EQ(whole.value()->serial, 42U);
    EXPECT_EQ(whole.value()->body.size(), 4U + 3000U + 1U);
    EXPECT_FALSE(receiver->frame_pending());
    const auto next = receiver->try_read_message();
    ASSERT_TRUE(next.has_value());
    ASSERT_TRUE(next.value().has_value());
    EXPECT_EQ(next.value()->serial, 43U);
}

TEST_F(SocketBoundary, BlockingReadResumesAFrameTheNonBlockingReadLeft) {
    bus::MessageWriter ping;
    ping.path(kReceiverPath).member("Ping");
    const auto valid = ping.build(bus::MessageType::method_call, 43);
    for (const std::size_t split : {std::size_t{5}, std::size_t{16}, valid.size() - 1}) {
        SCOPED_TRACE(split);
        ASSERT_TRUE(bus::bus_io::write_full(peer, std::span{valid}.first(split)));
        const auto part = receiver->try_read_message();
        ASSERT_TRUE(part.has_value());
        ASSERT_FALSE(part.value().has_value());
        ASSERT_TRUE(bus::bus_io::write_full(peer, std::span{valid}.subspan(split)));
        const auto whole = receiver->read_message();
        ASSERT_TRUE(whole.has_value());
        EXPECT_EQ(whole.value().serial, 43U);
    }
}

TEST_F(SocketBoundary, NonBlockingReadDrainsAnOversizeFrameAcrossCalls) {
    const auto oversized = frame(1024 * 1024);
    bus::MessageWriter ping;
    ping.path(kReceiverPath).member("Ping");
    const auto valid = ping.build(bus::MessageType::method_call, 43);
    std::jthread writer{[&] {
        (void)bus::bus_io::write_full(peer, oversized);
        (void)bus::bus_io::write_full(peer, valid);
    }};
    int calls = 0;
    bool dropped = false;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!dropped && std::chrono::steady_clock::now() < until) {
        ++calls;
        const auto step = receiver->try_read_message();
        if (!step.has_value()) {
            ASSERT_EQ(step.error().code(), ErrorCode::transport_message_dropped);
            dropped = true;
        } else {
            ASSERT_FALSE(step.value().has_value());
        }
    }
    ASSERT_TRUE(dropped);
    EXPECT_GE(calls, 16); // at most kMaxMessageBytes per call
    EXPECT_EQ(receiver->dropped_messages(), 1U);
    const auto next = receiver->read_message();
    writer.join();
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(next.value().serial, 43U);
}

TEST_F(SocketBoundary, StalledPartialFrameClosesANonBlockingConnection) {
    const auto bytes = frame(4096);
    ASSERT_TRUE(bus::bus_io::write_full(peer, std::span{bytes}.first(100)));
    ASSERT_TRUE(receiver->try_read_message().has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(bus::bus_io::kIoTimeoutMs + 50));
    const auto stalled = receiver->try_read_message();
    ASSERT_FALSE(stalled.has_value());
    EXPECT_EQ(stalled.error().code(), ErrorCode::transport_io);
    EXPECT_EQ(receiver->native_handle(), -1);
}

TEST(BusBoundary, VideoSettingsPersistAndReportsAreBoundToTheRegisteredProjection) {
    auto directory = (std::filesystem::temp_directory_path() / "aa-video-settings-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    const auto file = std::filesystem::path(directory) / "video-settings";

    aa::ipc::VideoSettings settings(file, aa::config::default_video_profiles(), false);
    ASSERT_TRUE(settings.load());
    aa::ipc::ProjectionPolicy policy{.ready = true, .video = &settings};
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, &policy});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    auto outsider = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client && outsider);
    const auto caps = client.value().get_capabilities();
    ASSERT_TRUE(caps);
    EXPECT_EQ(caps.value().at("video.settings"), "true");
    EXPECT_EQ(client.value().get_video_settings().error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(outsider.value().list_video_options().error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().set_video_profile("800x480@30:h264").error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().report_video_path(1, "software", "", false).error().code(),
              ErrorCode::ipc_peer_unauthorized);
    // 1.25.0: the display's support report decides what automatic plans.
    EXPECT_EQ(caps.value().count("video.support"), 0U);
    EXPECT_EQ(client.value().get_extended_capabilities().value().at("video.support"), "true");
    EXPECT_EQ(outsider.value().report_video_support("gpu_zero_copy", "").error().code(),
              ErrorCode::ipc_peer_unauthorized);
    EXPECT_FALSE(client.value().report_video_support("software", ""));
    // 1.26.0: nvdec_cpu has a report of its own; `automatic` ignores it.
    EXPECT_EQ(client.value().get_extended_capabilities().value().at("video.support.nvdec_cpu"), "true");
    ASSERT_TRUE(client.value().report_video_support("nvdec_cpu", ""));
    EXPECT_EQ(client.value().get_video_settings().value().at("planned.path"), "software");
    ASSERT_TRUE(client.value().report_video_support("gpu_zero_copy", ""));
    EXPECT_EQ(client.value().get_video_settings().value().at("planned.path"), "gpu_zero_copy");
    ASSERT_TRUE(client.value().report_video_support("gpu_zero_copy", "layout_unqualified"));
    EXPECT_EQ(client.value().get_video_settings().value().at("planned.path"), "software");
    EXPECT_EQ(client.value().get_video_settings().value().at("automatic.cause"), "layout_unqualified");

    const auto options = client.value().list_video_options();
    ASSERT_TRUE(options);
    ASSERT_EQ(options.value().size(), 7U);
    // 1.10.0: how ApplySettingsNow applies each row.
    EXPECT_EQ(options.value().front().at("takes_effect"), "next_session");
    EXPECT_EQ(options.value().back().at("takes_effect"), "next_session");
    EXPECT_EQ(options.value().front().at("apply_class"), "live_gap");
    EXPECT_EQ(options.value().back().at("apply_class"), "reconnect");
    const auto initial = client.value().get_video_settings();
    ASSERT_TRUE(initial);
    EXPECT_EQ(initial.value().at("requested.path"), "automatic");
    EXPECT_EQ(initial.value().at("planned.path"), "software");

    {
        const auto start = std::chrono::steady_clock::now();
        const auto res = client.value().set_video_path("gpu_zero_copy");
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        ASSERT_TRUE(res) << "error=" << aa::to_string(res.error().code())
                         << " elapsed_ms=" << elapsed_ms;
    }
    {
        const auto start = std::chrono::steady_clock::now();
        const auto res = client.value().set_video_profile("800x480@30:h264");
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        ASSERT_TRUE(res) << "error=" << aa::to_string(res.error().code())
                         << " elapsed_ms=" << elapsed_ms;
    }
    EXPECT_FALSE(client.value().set_video_profile("2560x1440@60:h265"));
    ASSERT_TRUE(client.value().start_projection());
    const auto active = client.value().get_video_settings();
    ASSERT_TRUE(active);
    EXPECT_EQ(active.value().at("planned.path"), "gpu_zero_copy");
    const auto projection = std::stoull(active.value().at("projection"));
    EXPECT_FALSE(client.value().report_video_path(projection, "software", "", false));
    EXPECT_FALSE(client.value().report_video_path(projection, "", "untrusted text", false));
    ASSERT_TRUE(client.value().report_video_path(projection, "", "not_built", false));
    {
        const auto start = std::chrono::steady_clock::now();
        const auto res = client.value().set_video_path("nvdec_cpu");
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        ASSERT_TRUE(res) << "error=" << aa::to_string(res.error().code())
                         << " elapsed_ms=" << elapsed_ms;
    }
    const auto pending = client.value().get_video_settings();
    ASSERT_TRUE(pending);
    EXPECT_EQ(pending.value().at("requested.path"), "nvdec_cpu");
    EXPECT_EQ(pending.value().at("planned.path"), "gpu_zero_copy");
    EXPECT_EQ(pending.value().at("effective.path"), "");
    EXPECT_EQ(pending.value().at("path.cause"), "not_built");
    EXPECT_EQ(pending.value().at("recommended.path"), "software");
    ASSERT_TRUE(client.value().stop_projection());
    EXPECT_FALSE(client.value().report_video_path(projection, "gpu_zero_copy", "", false));
    ASSERT_TRUE(client.value().start_projection());
    EXPECT_FALSE(client.value().report_video_path(projection, "gpu_zero_copy", "", false));

    ASSERT_TRUE(settings.writer().flush());
    aa::ipc::VideoSettings reopened(file, aa::config::default_video_profiles(), false);
    ASSERT_TRUE(reopened.load());
    const auto persisted = reopened.status({}, false);
    EXPECT_EQ(persisted.at("requested.path"), "nvdec_cpu");
    EXPECT_EQ(persisted.at("requested.profile"), "800x480@30:h264");
    const auto baseline = aa::config::default_video_profiles();
    EXPECT_EQ(reopened.begin_phone({}), std::vector<aa::protocol::VideoProfile>{baseline.back()});
    ASSERT_TRUE(reopened.set_profile("1280x720@30:h264"));
    EXPECT_EQ(reopened.status({}, false).at("session.profile"), "800x480@30:h264");
    EXPECT_EQ(reopened.begin_phone({}), std::vector<aa::protocol::VideoProfile>{baseline.front()});
    aa::ipc::VideoSettings removed(file, {baseline.back()}, true);
    ASSERT_TRUE(removed.load());
    EXPECT_TRUE(removed.begin_phone({}).empty());
    removed.retire_phone();
    EXPECT_EQ(removed.status({}, true).at("profile.status"), "profile_unavailable");
}

TEST(BusBoundary, EarlierReaderTimestampCannotEraseANewlyPublishedFix) {
    aa::ipc::LocationSource source;
    source.set_provider(true);
    // Model a reader paused after sampling time, while a writer publishes.
    constexpr std::int64_t sampled = 10000;
    constexpr std::int64_t published = sampled + 1;
    ASSERT_TRUE(source.update(aa::core::Location{published, 0, 0, 1000}, published));
    EXPECT_FALSE(source.current(sampled));
    const auto fresh = source.current(published);
    ASSERT_TRUE(fresh);
    EXPECT_EQ(fresh->monotonic_ms, published);
    EXPECT_FALSE(source.current(published + 5000));
}

TEST(BusBoundary, NavigationFocusIsPrivateAndReportsIntentSeparatelyFromPolicy) {
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start({static_cast<std::uint32_t>(::getuid())}, {ids, phones});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    auto outsider = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client && outsider);
    auto& control = service.value().service();
    EXPECT_TRUE(control.phone_navigation_focus());
    EXPECT_EQ(client.value().get_extended_capabilities().value().at("navigation.focus"), "true");
    EXPECT_FALSE(client.value().get_capabilities().value().contains("navigation.focus"));
    EXPECT_EQ(client.value().get_navigation_focus().error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(client.value().set_navigation_focus("head_unit").error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(outsider.value().get_navigation_focus().error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().set_navigation_focus("head_unit").error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(client.value().set_navigation_focus("invalid").error().code(), ErrorCode::invalid_argument);
    ASSERT_TRUE(client.value().set_navigation_focus("head_unit"));
    EXPECT_FALSE(control.phone_navigation_focus());
    EXPECT_EQ(client.value().get_navigation_focus().value().at("phone_request"), "none");
    control.report_navigation_request(true);
    control.report_navigation_request(true);
    const auto requested = client.value().get_navigation_focus();
    ASSERT_TRUE(requested);
    EXPECT_EQ(requested.value().at("sequence"), "2");
    EXPECT_EQ(requested.value().at("phone_request"), "request");
    EXPECT_EQ(requested.value().at("holder"), "head_unit");
    ASSERT_TRUE(client.value().set_navigation_focus("phone"));
    control.report_navigation_request(false);
    EXPECT_EQ(client.value().get_navigation_focus().value().at("phone_request"), "release");
    ASSERT_TRUE(client.value().set_navigation_focus("head_unit"));
    control.report_navigation_request(std::nullopt);
    EXPECT_EQ(client.value().get_navigation_focus().value().at("phone_request"), "none");
    EXPECT_FALSE(control.phone_navigation_focus());
    ASSERT_TRUE(client.value().unregister_consumer());
    EXPECT_TRUE(control.phone_navigation_focus());
}

TEST(BusBoundary, LocationIsConsumerOnlyAndCanBeWithdrawn) {
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start({static_cast<std::uint32_t>(::getuid())}, {ids, phones});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    auto outsider = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client && outsider);
    EXPECT_EQ(client.value().get_extended_capabilities().value().at("sensor.location"), "true");
    EXPECT_FALSE(client.value().get_capabilities().value().contains("sensor.location"));
    EXPECT_EQ(client.value().push_location({}).error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(client.value().set_location_provider(true).error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    auto& source = service.value().service().location();
    EXPECT_FALSE(source.declared());
    EXPECT_EQ(client.value().push_location({}).error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(outsider.value().set_location_provider(true).error().code(), ErrorCode::ipc_peer_unauthorized);
    ASSERT_TRUE(client.value().set_location_provider(true));
    EXPECT_TRUE(source.declared());
    EXPECT_FALSE(source.current());
    const auto now = aa::core::Location::now_ms();
    std::map<std::string, std::string> fix{{"latitude_e7", "-900000000"}, {"longitude_e7", "1800000000"},
        {"accuracy_mm", "1000"}, {"monotonic_ms", std::to_string(now)}, {"speed_mm_s", "0"},
        {"bearing_e6", "359999999"}, {"altitude_cm", "-4"}};
    for (const auto& [key, value] : std::map<std::string, std::string>{
        {"unknown", "1"}, {"latitude_e7", "900000001"}, {"longitude_e7", "-1800000001"},
        {"accuracy_mm", "0"}, {"speed_mm_s", "-1"}, {"bearing_e6", "360000000"},
        {"altitude_cm", "2147483648"}, {"monotonic_ms", std::to_string(now - 5000)}}) {
        auto invalid = fix;
        invalid[key] = value;
        EXPECT_EQ(client.value().push_location(invalid).error().code(), ErrorCode::invalid_argument);
    }
    ASSERT_TRUE(client.value().push_location(fix));
    EXPECT_EQ(client.value().push_location(fix).error().code(), ErrorCode::invalid_argument);
    EXPECT_EQ(outsider.value().push_location({}).error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_TRUE(source.current(now + 4999));
    EXPECT_FALSE(source.current(now + 5000));
    EXPECT_TRUE(source.declared());
    ASSERT_TRUE(client.value().push_location(fix));
    ASSERT_TRUE(client.value().push_location({}));
    EXPECT_FALSE(source.current());
    EXPECT_TRUE(source.declared());
    ASSERT_TRUE(client.value().push_location(fix));
    ASSERT_TRUE(client.value().set_location_provider(false));
    EXPECT_FALSE(source.declared());
    EXPECT_FALSE(source.current());
    EXPECT_EQ(client.value().push_location(fix).error().code(), ErrorCode::session_illegal_transition);
}

TEST(BusBoundary, DayNightRoundTripsOverTheBusAndPersists) {
    auto directory = (std::filesystem::temp_directory_path() / "aa-day-night-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    const auto file = std::filesystem::path(directory) / "day-night";
    aa::ipc::DayNightSettings settings{file};
    ASSERT_TRUE(settings.load());
    std::uint64_t session_seen = settings.generation();
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    aa::ipc::ControlBusService::Deps deps{ids, phones};
    deps.day_night = &settings;
    auto service = aa::ipc::ControlBusService::start({static_cast<std::uint32_t>(::getuid())}, std::move(deps));
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    auto outsider = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client && outsider);
    EXPECT_EQ(client.value().get_extended_capabilities().value().at("display.day_night"), "true");
    EXPECT_FALSE(client.value().get_capabilities().value().contains("display.day_night"));
    EXPECT_EQ(client.value().set_day_night("night").error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(outsider.value().set_day_night("night").error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().get_day_night().error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(client.value().get_day_night().value(),
              (std::map<std::string, std::string>{
                  {"mode", "day"}, {"takes_effect", "live"}, {"source", "default"}, {"save", "saved"}}));
    EXPECT_EQ(client.value().set_day_night("auto").error().code(), ErrorCode::invalid_argument);
    {
        const auto start = std::chrono::steady_clock::now();
        const auto res = client.value().set_day_night("night");
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        ASSERT_TRUE(res) << "error=" << aa::to_string(res.error().code())
                         << " elapsed_ms=" << elapsed_ms;
    }
    EXPECT_EQ(client.value().get_day_night().value().at("mode"), "night");
    // The session thread picks the change up for a live send.
    EXPECT_EQ(settings.take(session_seen), std::optional<bool>{true});
    pump.request_stop();
    pump.join();
    ASSERT_TRUE(settings.writer()->flush());
    aa::ipc::DayNightSettings restarted{file};
    ASSERT_TRUE(restarted.load());
    EXPECT_TRUE(restarted.night());
}

TEST(BusBoundary, RuntimeSettingsRoundTripOverTheBusAndPersist) {
    auto directory = (std::filesystem::temp_directory_path() / "aa-runtime-settings-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    const auto file = std::filesystem::path(directory) / "runtime-settings";
    aa::ipc::RuntimeSettings settings{{}, file};
    ASSERT_TRUE(settings.load());
    aa::ipc::ProjectionPolicy policy{};
    policy.runtime = &settings;
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    aa::ipc::ControlBusService::Deps deps{ids, phones};
    deps.projection_policy = &policy;
    auto service = aa::ipc::ControlBusService::start({static_cast<std::uint32_t>(::getuid())}, std::move(deps));
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    auto outsider = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client && outsider);
    EXPECT_EQ(client.value().get_extended_capabilities().value().at("settings.runtime"), "true");
    EXPECT_FALSE(client.value().get_capabilities().value().contains("settings.runtime"));
    EXPECT_EQ(client.value().set_runtime_setting("wireless.diagnostics", "on").error().code(),
              ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(outsider.value().set_runtime_setting("wireless.diagnostics", "on").error().code(),
              ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().get_runtime_settings().error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().reset_runtime_setting("wireless.diagnostics").error().code(),
              ErrorCode::ipc_peer_unauthorized);
    const auto rows = client.value().get_runtime_settings();
    ASSERT_TRUE(rows);
    ASSERT_EQ(rows.value().size(), 8U);
    EXPECT_EQ(rows.value().front().at("name"), "wireless.diagnostics");
    EXPECT_EQ(rows.value().front().at("source"), "default");
    EXPECT_EQ(client.value().set_runtime_setting("wireless.video_max_unacked", "9").error().code(),
              ErrorCode::invalid_argument);
    EXPECT_EQ(client.value().set_runtime_setting("wireless.audio_playout_ms", "0").error().code(),
              ErrorCode::invalid_argument);
    EXPECT_EQ(client.value().reset_runtime_setting("store_dir").error().code(), ErrorCode::invalid_argument);
    ASSERT_TRUE(client.value().set_runtime_setting("wired.idr_recovery", "transition"));
    ASSERT_TRUE(client.value().set_runtime_setting("wireless.diagnostics", "on"));
    ASSERT_TRUE(client.value().reset_runtime_setting("wireless.diagnostics"));
    const auto after = client.value().get_runtime_settings();
    ASSERT_TRUE(after);
    for (const auto& entry : after.value()) {
        if (entry.at("name") == "wired.idr_recovery") {
            EXPECT_EQ(entry.at("value"), "transition");
            EXPECT_EQ(entry.at("source"), "consumer");
        }
        if (entry.at("name") == "wireless.diagnostics") {
            EXPECT_EQ(entry.at("source"), "default");
        }
    }
    pump.request_stop();
    pump.join();
    ASSERT_TRUE(settings.writer()->flush());
    aa::ipc::RuntimeSettings restarted{{}, file};
    ASSERT_TRUE(restarted.load());
    EXPECT_EQ(restarted.idr_recovery(aa::ipc::RuntimeSettings::Transport::wired),
              aa::ipc::IdrRecoveryStrategy::transition);
    EXPECT_FALSE(restarted.diagnostics());
}

TEST(BusBoundary, DisplayDescriptionRoundTripsOverTheBusAndPersists) {
    auto directory = (std::filesystem::temp_directory_path() / "aa-display-description-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    const auto file = std::filesystem::path(directory) / "display-description";
    aa::config::Screen operator_screen;
    operator_screen.real_density = 200;
    aa::config::ContentMargins margins{operator_screen, {{{1280, 720}, {800, 480}}}};
    aa::ipc::DisplaySettings settings(file, operator_screen, false, margins);
    ASSERT_TRUE(settings.load());
    aa::ipc::ProjectionPolicy policy{.ready = true, .display = &settings};
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, &policy, {}, &margins});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    auto outsider = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client && outsider);
    const auto caps = client.value().get_extended_capabilities();
    ASSERT_TRUE(caps);
    EXPECT_EQ(caps.value().at("display.description"), "true");
    EXPECT_EQ(caps.value().at("display.description.experimental_geometry"), "false");
    EXPECT_FALSE(client.value().get_capabilities().value().contains("display.description"));
    EXPECT_EQ(client.value().get_display_description().error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(outsider.value().get_display_description().error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().set_display_description({{"density", "240"}}).error().code(),
              ErrorCode::ipc_peer_unauthorized);

    const auto initial = client.value().get_display_description();
    ASSERT_TRUE(initial);
    EXPECT_EQ(initial.value().at("request.status"), "none");
    EXPECT_EQ(initial.value().at("default.density"), "160");
    EXPECT_EQ(initial.value().at("default.real_density"), "200");
    EXPECT_EQ(initial.value().at("takes_effect"), "next_session");
    EXPECT_EQ(initial.value().at("apply_class"), "reconnect");
    EXPECT_EQ(initial.value().at("apply_class.density"), "reconnect");
    EXPECT_EQ(initial.value().at("apply_class.content_insets"), "live");

    const std::map<std::string, std::string> request{
        {"density", "automatic"},
        {"content_insets.top", "8"}, {"content_insets.bottom", "8"},
        {"content_insets.left", "16"}, {"content_insets.right", "16"},
        {"stable_content_insets.top", "8"}, {"stable_content_insets.bottom", "8"},
        {"stable_content_insets.left", "16"}, {"stable_content_insets.right", "16"},
        {"width", "1280"}, {"height", "720"}};
    ASSERT_TRUE(client.value().set_display_description(request));
    EXPECT_EQ(client.value().set_display_description({{"width_margin", "100"}, {"width", "1280"},
                                                      {"height", "720"}}).error().code(),
              ErrorCode::invalid_argument);
    EXPECT_EQ(client.value().set_display_description({{"ui_theme", "1"}}).error().code(),
              ErrorCode::invalid_argument);
    const auto saved = client.value().get_display_description();
    ASSERT_TRUE(saved);
    EXPECT_EQ(saved.value().at("request.status"), "active");
    EXPECT_EQ(saved.value().at("requested.density"), "automatic");
    // Automatic density from the operator's real density 200: bucket 160.
    EXPECT_EQ(saved.value().at("planned.density"), "160");
    EXPECT_EQ(saved.value().at("planned.real_density"), "200");
    EXPECT_EQ(saved.value().at("planned.stable_content_insets.left"), "16");

    aa::config::ContentMargins reopened_margins{operator_screen, {{{1280, 720}, {800, 480}}}};
    ASSERT_TRUE(settings.writer().flush());
    aa::ipc::DisplaySettings reopened(file, operator_screen, false, reopened_margins);
    ASSERT_TRUE(reopened.load());
    const auto advertised = reopened_margins.begin(std::array<aa::config::ScreenExtent, 2>{{{1280, 720}, {800, 480}}});
    EXPECT_EQ(advertised->content_insets, (aa::config::ScreenInsets{8, 8, 16, 16}));
    EXPECT_EQ(advertised->real_density, 200U);
}

// #392: a disk that stalls inside fsync. Every setter must still answer inside
// the client's 2 s reply deadline, other calls must keep being served, and the
// changes must be on disk once the disk recovers and the settings are gone.
TEST(BusBoundary, StalledDiskNeitherFailsSettersNorBlocksOtherCalls) {
    namespace faults = aa::trust::test::faults;
    using namespace std::chrono_literals;
    auto directory = (std::filesystem::temp_directory_path() / "aa-stall-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    const std::filesystem::path root{directory};
    const std::vector<aa::config::ContentMargins::Offer> offers{{{1280, 720}, {800, 480}}};
    {
        aa::ipc::VideoSettings video(root / "video-settings", aa::config::default_video_profiles(), false);
        aa::config::ContentMargins margins{{}, offers};
        aa::ipc::DisplaySettings display(root / "display-description", {}, false, margins);
        aa::ipc::RuntimeSettings runtime{{}, root / "runtime-settings"};
        aa::ipc::DayNightSettings day_night{root / "day-night"};
        aa::ipc::ProjectionPolicy policy{.ready = true, .video = &video, .display = &display, .runtime = &runtime};
        aa::ipc::test::SequencePairingIds ids;
        aa::ipc::test::RecordingPhoneDirectory phones;
        aa::ipc::ControlBusService::Deps deps{ids, phones};
        deps.projection_policy = &policy;
        deps.content_margins = &margins;
        deps.day_night = &day_night;
        auto service = aa::ipc::ControlBusService::start({static_cast<std::uint32_t>(::getuid())}, std::move(deps));
        ASSERT_TRUE(service);
        std::jthread pump([&](std::stop_token stop) {
            while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
        });
        auto client = aa::ipc::ControlBusClient::connect();
        auto other = aa::ipc::ControlBusClient::connect();
        ASSERT_TRUE(client && other);
        ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));

        faults::ScopedStall stall;
        const auto timed = [](const char* name, auto&& call) {
            const auto start = std::chrono::steady_clock::now();
            const auto result = call();
            const auto elapsed = std::chrono::steady_clock::now() - start;
            EXPECT_TRUE(result) << name << " error=" << aa::to_string(result.error().code());
            EXPECT_LT(elapsed, 1s) << name;
        };
        auto& bus = client.value();
        timed("SetDayNight", [&] { return bus.set_day_night("night"); });
        timed("Ping", [&] { return other.value().ping(); });
        timed("SetVideoPath", [&] { return bus.set_video_path("software"); });
        timed("SetVideoProfile", [&] { return bus.set_video_profile("800x480@30:h264"); });
        timed("SetDisplayDescription", [&] { return bus.set_display_description({{"density", "240"}}); });
        timed("SetRuntimeSetting", [&] { return bus.set_runtime_setting("wired.idr_recovery", "nudge"); });
        timed("SetRuntimeSetting again", [&] { return bus.set_runtime_setting("wireless.diagnostics", "on"); });
        timed("ResetRuntimeSetting", [&] { return bus.reset_runtime_setting("wireless.diagnostics"); });
        timed("GetDayNight", [&] { return bus.get_day_night(); });
        EXPECT_EQ(bus.get_day_night().value().at("save"), "pending");
        EXPECT_EQ(bus.get_video_settings().value().at("save"), "pending");
        EXPECT_EQ(bus.get_display_description().value().at("save"), "pending");
        EXPECT_EQ(bus.get_runtime_settings().value().front().at("save"), "pending");
        EXPECT_FALSE(std::filesystem::exists(root / "day-night"));
        // The disk recovers during shutdown, after the last call.
        stall.release_after(300ms);
        pump.request_stop();
        pump.join();
        service.value().close();
    }
    aa::ipc::VideoSettings video(root / "video-settings", aa::config::default_video_profiles(), false);
    ASSERT_TRUE(video.load());
    EXPECT_EQ(video.requested_path(), "software");
    EXPECT_EQ(video.requested_profile(), "800x480@30:h264");
    aa::config::ContentMargins margins{{}, offers};
    aa::ipc::DisplaySettings display(root / "display-description", {}, false, margins);
    ASSERT_TRUE(display.load());
    EXPECT_EQ(display.planned(std::nullopt).density, 240U);
    aa::ipc::RuntimeSettings runtime{{}, root / "runtime-settings"};
    ASSERT_TRUE(runtime.load());
    EXPECT_EQ(runtime.wired_worker_arguments(), (std::vector<std::string>{"--idr-recovery", "nudge"}));
    EXPECT_FALSE(runtime.diagnostics());
    aa::ipc::DayNightSettings day_night{root / "day-night"};
    ASSERT_TRUE(day_night.load());
    EXPECT_TRUE(day_night.night());
}

// Review of #351: GetCapabilities must stay readable by unchanged 1.4-1.6
// clients, which refuse a reply over 16 entries. get_capabilities() is the
// 1.6 client code path, byte for byte (16 entries, 4096 bytes). Run it against
// everything the packaged supervisor turns on.
TEST(BusBoundary, LegacyCapabilitiesFitA16ClientUnderTheFullPackagedPolicy) {
    auto directory = (std::filesystem::temp_directory_path() / "aa-full-policy-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    aa::ipc::VideoSettings video(std::filesystem::path(directory) / "video-settings",
                                 aa::config::default_video_profiles(), false);
    ASSERT_TRUE(video.load());
    aa::config::Screen operator_screen;
    aa::config::ContentMargins margins{operator_screen, {{{1280, 720}, {800, 480}}}};
    aa::ipc::DisplaySettings display(std::filesystem::path(directory) / "display-description",
                                     operator_screen, true, margins);
    ASSERT_TRUE(display.load());
    aa::ipc::LiveApply apply{video, display, margins, {}};
    aa::ipc::ProjectionPolicy policy{.ready = false, .video = &video, .display = &display, .apply = &apply};
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())},
        {ids, phones, nullptr, {}, &policy, {}, &margins, true});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);

    const auto legacy = client.value().get_capabilities();
    ASSERT_TRUE(legacy) << static_cast<int>(legacy.error().code());
    EXPECT_LE(legacy.value().size(), 16U);
    EXPECT_EQ(legacy.value().at("contract.semver"), "1.28.0");
    EXPECT_EQ(legacy.value().at("projection.mode.current"), "pairing_only");
    EXPECT_EQ(legacy.value().at("video.settings"), "true");
    EXPECT_EQ(legacy.value().at("display.live_margins"), "true");
    EXPECT_EQ(legacy.value().at("display.live_margins.wired"), "next_session");
    EXPECT_FALSE(legacy.value().contains("display.description"));

    const auto extended = client.value().get_extended_capabilities();
    ASSERT_TRUE(extended);
    EXPECT_GT(extended.value().size(), 16U);
    for (const auto& [key, value] : legacy.value()) EXPECT_EQ(extended.value().at(key), value) << key;
    EXPECT_EQ(extended.value().at("display.description"), "true");
    EXPECT_EQ(extended.value().at("display.description.experimental_geometry"), "true");
    EXPECT_EQ(extended.value().at("settings.apply_now"), "true");  // #359
    EXPECT_FALSE(legacy.value().contains("settings.apply_now"));
}

TEST(BusBoundary, ScreenVisibleRoundTripsBeforeStart) {
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid()), true}, {ids, phones});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);
    EXPECT_FALSE(client.value().get_capabilities().value().contains("display.screen_visible"));
    ASSERT_FALSE(client.value().set_screen_visible(false));
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    for (bool visible : {false, true}) {
        ASSERT_TRUE(client.value().set_screen_visible(visible));
        const auto caps = client.value().get_extended_capabilities();
        ASSERT_TRUE(caps);
        EXPECT_EQ(caps.value().at("display.screen_visible"), visible ? "true" : "false");
    }
}

TEST(BusBoundary, ApplyNowRoundTripsOverTheBus) {
    // #359 and #357: ApplySettingsNow and GetApplyStatus through the real bus,
    // with each authorization error on the wire.
    auto directory = (std::filesystem::temp_directory_path() / "aa-apply-now-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    aa::ipc::VideoSettings video(std::filesystem::path(directory) / "video-settings",
                                 aa::config::default_video_profiles(), false);
    ASSERT_TRUE(video.load());
    aa::config::ContentMargins margins{{}, video.margin_offers()};
    aa::ipc::DisplaySettings display(std::filesystem::path(directory) / "display-description", {}, false, margins);
    ASSERT_TRUE(display.load());
    aa::ipc::LiveApply apply{video, display, margins, {}};
    aa::ipc::ProjectionPolicy policy{.ready = false, .video = &video, .display = &display, .apply = &apply};
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, &policy, {}, &margins, true});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    auto outsider = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client && outsider);
    // No consumer registered: ConsumerRejected.
    EXPECT_EQ(client.value().apply_settings_now().error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(client.value().get_apply_status().error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    // Another caller holds the registration: PeerUnauthorized.
    EXPECT_EQ(outsider.value().apply_settings_now().error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().get_apply_status().error().code(), ErrorCode::ipc_peer_unauthorized);
    // Not projecting: everything waits for the next session.
    EXPECT_EQ(client.value().apply_settings_now().value(), "next_session");
    EXPECT_EQ(client.value().get_apply_status().value(),
              (std::map<std::string, std::string>{{"outcome", "idle"}}));
}

} // namespace

namespace {

const aa::ipc::VideoOption* find_option(const std::vector<aa::ipc::VideoOption>& options,
                                        std::string_view kind, std::string_view value) {
    for (const auto& option : options) {
        if (option.at("kind") == kind && option.at("value") == value) return &option;
    }
    return nullptr;
}

} // namespace

// #350 review: a poll reply requested under one registration must not be
// returned after the client unregisters and registers again.
TEST(BusBoundary, PollRepliesDoNotSurviveReRegistration) {
    aa::ipc::VideoSettings settings({}, aa::config::default_video_profiles(), false);
    aa::ipc::ProjectionPolicy policy{.ready = true, .video = &settings};
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, &policy});
    ASSERT_TRUE(service);
    std::atomic<bool> paused{false};
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            if (paused.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds{5});
                continue;
            }
            if (!service.value().cycle(aa::core::Milliseconds{10})) break;
        }
    });
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    ASSERT_TRUE(client.value().start_projection());

    // Queue a settings poll while projecting and let its reply arrive unread.
    paused.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    const auto queued = client.value().poll_video_settings();
    ASSERT_TRUE(queued);
    EXPECT_FALSE(queued.value());
    paused.store(false);
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    // Unregistering reads that reply off the socket while it waits for its own.
    ASSERT_TRUE(client.value().unregister_consumer());
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    const auto fresh = client.value().get_video_settings();
    ASSERT_TRUE(fresh);
    EXPECT_EQ(fresh.value().at("projection"), "0");
    std::optional<std::map<std::string, std::string>> polled;
    for (int attempt = 0; attempt < 100 && !polled; ++attempt) {
        auto result = client.value().poll_video_settings();
        ASSERT_TRUE(result);
        if (result.value()) polled = std::move(result.value());
        static_cast<void>(client.value().wait_signal(aa::core::Milliseconds{10}));
    }
    ASSERT_TRUE(polled);
    EXPECT_EQ(polled->at("projection"), "0");
}

// #347: a saved profile that a later flag change removes is refused, never
// replaced. The refusal is visible at once, signalled once per projection, and
// the option list keeps the saved row so a UI can show and replace it.
TEST(BusBoundary, UnavailableSavedProfileIsRefusedOnceAndListedForReplacement) {
    auto directory = (std::filesystem::temp_directory_path() / "aa-video-unavailable-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    const auto file = std::filesystem::path(directory) / "video-settings";
    const std::vector<aa::protocol::VideoProfile> wide{
        {1920, 1080, 60}, {1920, 1080, 30}, {1280, 720, 30}, {800, 480, 30}};
    {
        aa::ipc::VideoSettings saved(file, wide, true);
        ASSERT_TRUE(saved.load());
        ASSERT_TRUE(saved.set_profile("1920x1080@60:h264"));
        EXPECT_TRUE(saved.profile_offerable());
        EXPECT_EQ(saved.gate_phone(), aa::ipc::VideoSettings::PhoneGate::open);
    }
    const auto baseline = aa::config::default_video_profiles();
    aa::ipc::VideoSettings settings(file, baseline, false);
    ASSERT_TRUE(settings.load());
    EXPECT_EQ(settings.requested_profile(), "1920x1080@60:h264");
    EXPECT_FALSE(settings.profile_offerable());

    const auto options = settings.options({});
    const auto* saved_row = find_option(options, "profile", "1920x1080@60:h264");
    ASSERT_NE(saved_row, nullptr);
    EXPECT_EQ(saved_row->at("available"), "false");
    EXPECT_EQ(saved_row->at("recommended"), "false");
    EXPECT_EQ(saved_row->at("qualified"), "false");
    EXPECT_NE(saved_row->at("reason").find("no longer includes it"), std::string::npos);
    for (const auto& option : options) {
        if (option.at("kind") == "profile" && &option != saved_row) {
            EXPECT_EQ(option.at("available"), "true");
        }
    }
    EXPECT_FALSE(settings.set_profile("1920x1080@60:h264"));

    settings.begin_projection();
    EXPECT_EQ(settings.status({}, true).at("profile.status"), "idle");
    using Gate = aa::ipc::VideoSettings::PhoneGate;
    EXPECT_EQ(settings.gate_phone(), Gate::newly_refused);
    for (int attempt = 0; attempt < 5; ++attempt) EXPECT_EQ(settings.gate_phone(), Gate::refused);
    auto status = settings.status({}, true);
    EXPECT_EQ(status.at("profile.status"), "profile_unavailable");
    EXPECT_EQ(status.at("session.profile"), "1920x1080@60:h264");
    EXPECT_EQ(status.at("offered.profile"), "");
    EXPECT_EQ(status.at("preferred.profile"), "1280x720@30:h264");
    settings.retire_phone();
    EXPECT_EQ(settings.status({}, true).at("profile.status"), "profile_unavailable");

    // A new projection request signals again.
    settings.end_projection();
    EXPECT_EQ(settings.status({}, false).at("profile.status"), "idle");
    settings.begin_projection();
    EXPECT_EQ(settings.gate_phone(), Gate::newly_refused);

    // Choosing an offered profile reopens the gate and clears the refusal.
    ASSERT_TRUE(settings.set_profile("1280x720@30:h264"));
    EXPECT_EQ(settings.gate_phone(), Gate::open);
    EXPECT_EQ(settings.status({}, true).at("profile.status"), "idle");
    EXPECT_EQ(find_option(settings.options({}), "profile", "1920x1080@60:h264"), nullptr);
    EXPECT_EQ(settings.begin_phone({}), std::vector<aa::protocol::VideoProfile>{baseline.front()});
}

// #348: the automatic row's reason names the operator's list when it sets the order.
TEST(BusBoundary, AutomaticProfileReasonNamesTheOperatorOrder) {
    const auto baseline = aa::config::default_video_profiles();
    const aa::ipc::VideoSettings panel({}, baseline, false);
    const auto panel_options = panel.options({});
    const auto* automatic = find_option(panel_options, "profile", "automatic");
    ASSERT_NE(automatic, nullptr);
    EXPECT_EQ(automatic->at("reason"), "Offer the baseline profiles in panel preference order.");
    EXPECT_EQ(automatic->at("available"), "true");

    const aa::ipc::VideoSettings operator_list({}, {{1920, 1080, 60}, {1280, 720, 30}}, true);
    const auto operator_options = operator_list.options({});
    automatic = find_option(operator_options, "profile", "automatic");
    ASSERT_NE(automatic, nullptr);
    EXPECT_EQ(automatic->at("reason"), "Offer the receiver's --video-profiles list in the operator's order.");
}

// #335: the packaged receiver checks content margins against exactly the
// offers begin_phone() can return. Each one must be declared, under every
// viewport and every profile setting.
TEST(BusBoundary, VideoSettingsDeclareEveryOfferBeginPhoneCanReturn) {
    using Margins = aa::config::ContentMargins;
    auto directory = (std::filesystem::temp_directory_path() / "aa-margin-offers-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    const auto file = std::filesystem::path(directory) / "video-settings";
    const std::vector<aa::protocol::VideoProfile> custom{{800, 480, 30}, {1920, 1080, 30}, {1280, 720, 30}};
    std::vector<std::optional<aa::ipc::Viewport>> viewports{std::nullopt};
    for (const auto width : std::array<std::uint16_t, 8>{0, 640, 800, 1024, 1280, 1600, 1920, 4000}) {
        for (const auto height : std::array<std::uint16_t, 8>{0, 400, 480, 600, 720, 900, 1080, 3000}) {
            // DPI and path are varied too, so a later begin_phone() branch
            // keyed on either cannot return an undeclared offer unnoticed.
            for (const auto dpi : std::array<std::uint32_t, 4>{0, 120, 160, 640}) {
                viewports.push_back(aa::ipc::Viewport{width, height, dpi});
            }
        }
    }
    for (const auto& [profiles, operator_profiles] : std::vector<std::pair<std::vector<aa::protocol::VideoProfile>, bool>>{
             {aa::config::default_video_profiles(), false}, {custom, false}, {custom, true}}) {
        aa::ipc::VideoSettings settings(file, profiles, operator_profiles);
        const auto offers = settings.margin_offers();
        // With both hardware paths usable, automatic can return every offer it ever makes.
        ASSERT_TRUE(settings.report_support(aa::ipc::kZeroCopyVideo, ""));
        ASSERT_TRUE(settings.report_support(aa::ipc::kCopyVideo, ""));
        std::vector<std::string> settings_names{std::string{aa::ipc::kAutomaticVideo}};
        for (const auto& profile : profiles) settings_names.push_back(aa::config::video_profile_name(profile));
        for (const auto path : {aa::ipc::kAutomaticVideo, aa::ipc::kSoftwareVideo, aa::ipc::kCopyVideo,
                                aa::ipc::kZeroCopyVideo}) {
            ASSERT_TRUE(settings.set_path(path)) << path;
            // Activate the saved path, as StartProjection does, so a branch
            // keyed on the projection's path is exercised too (#346).
            settings.begin_projection();
            for (const auto& name : settings_names) {
                ASSERT_TRUE(settings.set_profile(name)) << name;
                for (const auto& viewport : viewports) {
                    const auto offer = aa::config::offer_extents(settings.begin_phone(viewport));
                    settings.end_phone();
                    if (offer.empty()) continue;
                    EXPECT_NE(std::ranges::find(offers, offer), offers.end())
                        << path << ' ' << name << ' ' << (viewport ? viewport->width : 0) << 'x'
                        << (viewport ? viewport->height : 0) << '@' << (viewport ? viewport->dpi : 0);
                }
            }
            settings.end_projection();
        }
    }

    // The default policy offers 720p then 800x480, either one alone, or both
    // after 1080p, but never 800x480 ahead of 720p, so top 2 / bottom 478 at
    // 720p is valid (at 1080p it is exactly the 360-row floor).
    aa::ipc::VideoSettings defaults(file, aa::config::default_video_profiles(), false);
    EXPECT_EQ(defaults.margin_offers(),
              (std::vector<Margins::Offer>{{{1280, 720}, {800, 480}}, {{800, 480}},
                                           {{1920, 1080}, {1280, 720}, {800, 480}}, {{1280, 720}}}));
    Margins margins{{}, defaults.margin_offers()};
    const Margins::Geometry tall{{1280, 720}, {2, 478, 0, 0}};
    EXPECT_EQ(margins.set(tall, Margins::Clock::time_point{}).value(), Margins::Outcome::next_session);
    // An operator order that leads with 800x480 does refuse it.
    aa::ipc::VideoSettings reordered(file, {{800, 480, 30}, {1280, 720, 30}}, true);
    Margins operator_margins{{}, reordered.margin_offers()};
    EXPECT_EQ(operator_margins.set(tall, Margins::Clock::time_point{}).error().code(), ErrorCode::invalid_argument);
}

TEST(BusBoundary, ContentMarginsAreConsumerOnlyAndReportTheActiveGeometry) {
    using Margins = aa::config::ContentMargins;
    constexpr aa::config::ScreenExtent extent{1280, 720};
    Margins margins{{}, {{extent}}};
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, {}, {}, &margins});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    auto outsider = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client && outsider);
    EXPECT_EQ(client.value().get_capabilities().value().at("display.live_margins"), "true");
    const Margins::Geometry half{extent, {0, 0, 640, 0}};
    EXPECT_EQ(client.value().set_content_margins(half).error().code(), ErrorCode::ipc_consumer_rejected);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(outsider.value().get_content_margins_status().error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(outsider.value().set_content_margins(half).error().code(), ErrorCode::ipc_peer_unauthorized);
    // A refused geometry crosses the bus as InvalidArgs and reaches the
    // caller as invalid_argument, not as a malformed request (#335).
    EXPECT_EQ(client.value().set_content_margins({extent, {0, 0, 961, 0}}).error().code(),
              ErrorCode::invalid_argument);

    EXPECT_EQ(client.value().set_content_margins(half).value(), "next_session");
    EXPECT_EQ(margins.begin(std::array{extent})->margins, half.margins);
    margins.select(extent);
    const Margins::Geometry third{extent, {0, 0, 854, 0}};
    EXPECT_EQ(client.value().set_content_margins(third).value(), "pending");
    EXPECT_EQ(client.value().get_content_margins_status().value().at("left"), "640");
    EXPECT_EQ(margins.take(Margins::Clock::now()), third.margins);
    margins.acknowledge(third.margins, Margins::Clock::now());
    const auto status = client.value().get_content_margins_status();
    ASSERT_TRUE(status);
    EXPECT_EQ(status.value().at("outcome"), "applied_live");
    EXPECT_EQ(status.value().at("left"), "854");
    EXPECT_FALSE(status.value().contains("reason"));
}

// Review of #351: a refused session start reaches the consumer as
// reason=offer_refused, ahead of offer_unchecked.
TEST(BusBoundary, ContentMarginsStatusReportsARefusedSessionStart) {
    using Margins = aa::config::ContentMargins;
    constexpr aa::config::ScreenExtent primary{1280, 720};
    constexpr aa::config::ScreenExtent fallback{800, 480};
    aa::config::Screen operator_screen;
    operator_screen.margins = aa::config::ScreenInsets{0, 0, 950, 0};
    Margins margins{operator_screen, {{primary, fallback}}};
    int refusals = 0;
    margins.set_refusal_observer([&] { ++refusals; });
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, {}, {}, &margins});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(client.value().set_content_margins({primary, {0, 0, 0, 0}}).value(), "next_session");
    auto described = operator_screen;
    described.width_margin = 100;
    ASSERT_TRUE(margins.set_baseline(described));
    EXPECT_EQ(margins.begin(std::array{fallback, primary}), std::nullopt);
    EXPECT_EQ(refusals, 1);
    const auto refused = client.value().get_content_margins_status();
    ASSERT_TRUE(refused);
    EXPECT_EQ(refused.value().at("reason"), "offer_refused");
    EXPECT_FALSE(refused.value().contains("width"));
    margins.end();
    // Still reported after the failed link ends, until a start succeeds.
    EXPECT_EQ(client.value().get_content_margins_status().value().at("reason"), "offer_refused");
    ASSERT_TRUE(margins.begin(std::array{primary, fallback}));
    EXPECT_FALSE(client.value().get_content_margins_status().value().contains("reason"));
    EXPECT_EQ(refusals, 1);
}

// #355: a margins status poll queued while offer_refused is set must not
// report it after SetDisplayDescription has cleared it.
TEST(BusBoundary, DisplayDescriptionSetterDropsAQueuedMarginsStatus) {
    using Margins = aa::config::ContentMargins;
    constexpr aa::config::ScreenExtent primary{1280, 720};
    constexpr aa::config::ScreenExtent fallback{800, 480};
    auto directory = (std::filesystem::temp_directory_path() / "aa-description-poll-XXXXXX").string();
    ASSERT_NE(::mkdtemp(directory.data()), nullptr);
    struct Cleanup {
        const std::string& path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{directory};
    aa::config::Screen operator_screen;
    operator_screen.margins = aa::config::ScreenInsets{0, 0, 950, 0};
    Margins margins{operator_screen, {{primary, fallback}}};
    aa::ipc::DisplaySettings settings(std::filesystem::path(directory) / "display-description", operator_screen,
                                      false, margins);
    ASSERT_TRUE(settings.load());
    aa::ipc::ProjectionPolicy policy{.ready = true, .display = &settings};
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, &policy, {}, &margins});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(client.value().set_content_margins({primary, {0, 0, 0, 0}}).value(), "next_session");
    auto described = operator_screen;
    described.width_margin = 100;
    ASSERT_TRUE(margins.set_baseline(described));
    ASSERT_EQ(margins.begin(std::array{fallback, primary}), std::nullopt);
    margins.end();
    ASSERT_EQ(client.value().get_content_margins_status().value().at("reason"), "offer_refused");

    // Queue a poll and let the receiver answer it while the reason is set.
    const auto queued = client.value().poll_content_margins_status();
    ASSERT_TRUE(queued);
    ASSERT_FALSE(queued.value());
    std::this_thread::sleep_for(std::chrono::milliseconds{100});
    ASSERT_TRUE(client.value().set_display_description({{"density", "automatic"}}));
    EXPECT_FALSE(client.value().get_content_margins_status().value().contains("reason"));
    for (int attempt = 0; attempt < 100; ++attempt) {
        static_cast<void>(client.value().wait_signal(aa::core::Milliseconds{10}));
        const auto status = client.value().poll_content_margins_status();
        ASSERT_TRUE(status);
        if (status.value()) {
            EXPECT_FALSE(status.value()->contains("reason"));
            return;
        }
    }
    ADD_FAILURE() << "The status poll never completed";
}

TEST(BusBoundary, ContentMarginsStatusReportsARequestSkippedAtSessionStart) {
    using Margins = aa::config::ContentMargins;
    constexpr aa::config::ScreenExtent primary{1280, 720};
    constexpr aa::config::ScreenExtent fallback{800, 480};
    Margins margins{{}, {{primary, fallback}}};
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones, nullptr, {}, {}, {}, &margins});
    ASSERT_TRUE(service);
    std::jthread pump([&](std::stop_token stop) {
        while (!stop.stop_requested() && service.value().cycle(aa::core::Milliseconds{10})) {}
    });
    auto client = aa::ipc::ControlBusClient::connect();
    ASSERT_TRUE(client);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    EXPECT_EQ(client.value().set_content_margins({primary, {1, 479, 0, 0}}).value(), "next_session");
    EXPECT_FALSE(client.value().get_content_margins_status().value().contains("reason"));
    // The session starts on an offer the receiver did not declare.
    EXPECT_EQ(margins.begin(std::array{fallback, primary})->margins, std::nullopt);
    margins.select(fallback);
    const auto skipped = client.value().get_content_margins_status();
    ASSERT_TRUE(skipped);
    EXPECT_EQ(skipped.value().at("outcome"), "next_session");
    EXPECT_EQ(skipped.value().at("reason"), "offer_unchecked");
    EXPECT_EQ(skipped.value().at("left"), "0");
    margins.end();
    EXPECT_EQ(margins.begin(std::array{primary, fallback})->margins, (aa::config::ScreenInsets{1, 479, 0, 0}));
    EXPECT_FALSE(client.value().get_content_margins_status().value().contains("reason"));
}

#include <sys/wait.h>

// #479: stopping the receiver process with SIGSTOP while peer-credential
// lookups and queued calls are in flight must not permanently kill registration
// with PeerUnauthorized after SIGCONT.
TEST(BusBoundary, RegisterConsumerRecoversAfterProcessFreezeWithQueuedCalls) {
    int ready_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(ready_pipe), 0);
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(ready_pipe[0]);
        aa::ipc::test::SequencePairingIds ids;
        aa::ipc::test::RecordingPhoneDirectory phones;
        auto service = aa::ipc::ControlBusService::start(
            {static_cast<std::uint32_t>(::getuid())}, {ids, phones});
        if (!service) _exit(2);
        const char ok = '1';
        static_cast<void>(::write(ready_pipe[1], &ok, 1));
        ::close(ready_pipe[1]);
        for (;;) {
            auto step = service.value().cycle(aa::core::Milliseconds{3});
            if (!step) _exit(3);
        }
    }
    ::close(ready_pipe[1]);
    char ready_byte = 0;
    ASSERT_EQ(::read(ready_pipe[0], &ready_byte, 1), 1);
    ::close(ready_pipe[0]);
    struct ChildGuard {
        pid_t pid;
        ~ChildGuard() {
            if (pid > 0) {
                ::kill(pid, SIGCONT);
                ::kill(pid, SIGKILL);
                int status = 0;
                ::waitpid(pid, &status, 0);
            }
        }
    } guard{child};

    auto conn_res = bus::BusConnection::connect_session();
    ASSERT_TRUE(conn_res);
    auto& conn = conn_res.value();
    ASSERT_TRUE(conn.request_name(BusName{kConsumerName}));
    auto owner = conn.get_name_owner(BusName{kReceiverName});
    ASSERT_TRUE(owner);

    // Initial RegisterConsumer succeeds.
    {
        bus::MessageWriter call;
        call.destination(kReceiverName)
            .path(kReceiverPath)
            .interface_name("org.custom.AndroidAutoReceiver1")
            .member("RegisterConsumer")
            .body_signature("s")
            .put_string(kConsumerName);
        auto serial = conn.send_message(bus::MessageType::method_call, call);
        ASSERT_TRUE(serial);
        auto reply = conn.await_reply(serial.value(), owner.value());
        ASSERT_TRUE(reply);
        ASSERT_EQ(reply.value().type, bus::MessageType::method_return);
    }

    // Fire continuous authorized calls (driving BusPeerLookup) and SIGSTOP in the middle.
    std::atomic<bool> stop_storm{false};
    std::jthread storm([&] {
        auto storm_conn_res = bus::BusConnection::connect_session();
        if (!storm_conn_res) return;
        auto& storm_conn = storm_conn_res.value();
        while (!stop_storm.load(std::memory_order_relaxed)) {
            bus::MessageWriter call;
            call.destination(kReceiverName)
                .path(kReceiverPath)
                .interface_name("org.custom.AndroidAutoReceiver1")
                .member("ListPhones")
                .body_signature("");
            if (!storm_conn.send_message(bus::MessageType::method_call, call)) break;
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds{10});
    ASSERT_EQ(::kill(child, SIGSTOP), 0);

    // Queue many calls while the receiver is frozen.
    for (int i = 0; i < 60; ++i) {
        bus::MessageWriter call;
        call.destination(kReceiverName)
            .path(kReceiverPath)
            .interface_name("org.custom.AndroidAutoReceiver1")
            .member("ListPhones")
            .body_signature("");
        static_cast<void>(conn.send_message(bus::MessageType::method_call, call));
    }
    stop_storm.store(true, std::memory_order_relaxed);
    storm.join();

    // Hold stopped longer than bus_io::kIoTimeoutMs (2000 ms).
    std::this_thread::sleep_for(std::chrono::milliseconds{2500});
    ASSERT_EQ(::kill(child, SIGCONT), 0);

    // Release consumer name from old connection and re-register on a fresh connection:
    // registration must succeed without restarting the receiver.
    static_cast<void>(conn.release_name(BusName{kConsumerName}));
    auto fresh_res = bus::BusConnection::connect_session();
    ASSERT_TRUE(fresh_res);
    auto& fresh = fresh_res.value();
    ASSERT_TRUE(fresh.request_name(BusName{kConsumerName}));

    bool registered = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        bus::MessageWriter call;
        call.destination(kReceiverName)
            .path(kReceiverPath)
            .interface_name("org.custom.AndroidAutoReceiver1")
            .member("RegisterConsumer")
            .body_signature("s")
            .put_string(kConsumerName);
        auto serial = fresh.send_message(bus::MessageType::method_call, call);
        ASSERT_TRUE(serial);
        auto reply = fresh.await_reply(serial.value(), owner.value());
        ASSERT_TRUE(reply) << "attempt " << attempt
                           << " await_reply failed: " << static_cast<int>(reply.error().code());
        if (reply.value().type == bus::MessageType::method_return) {
            registered = true;
            break;
        }
        EXPECT_NE(reply.value().error_name,
                  "org.custom.AndroidAutoReceiver1.Error.PeerUnauthorized");
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
    EXPECT_TRUE(registered) << "RegisterConsumer did not recover after SIGSTOP/SIGCONT";
}

// Runs the service on one thread, which also emits the diagnostics a test asks for.
// ControlBusService is single-threaded: a test thread must not call into it meanwhile.
class EmittingPump final {
public:
    EmittingPump(aa::ipc::ControlBusService& service, std::string event)
        : thread_([this, &service, event = std::move(event)](std::stop_token stop) {
              do {
                  for (auto seq = emitted_.load() + 1; seq <= wanted_.load(); ++seq) {
                      service.service().emit_diagnostic(aa::ipc::DiagnosticSeverity::info, event, seq);
                      emitted_.store(seq);
                  }
              } while (!stop.stop_requested() && service.cycle(aa::core::Milliseconds{5}));
          }) {}

    // Emits every sequence number up to `last` that has not been emitted yet.
    [[nodiscard]] bool emit_through(std::uint64_t last) {
        wanted_.store(last);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (emitted_.load() < last) {
            if (std::chrono::steady_clock::now() >= until) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return true;
    }

private:
    std::atomic<std::uint64_t> wanted_{0};
    std::atomic<std::uint64_t> emitted_{0};
    std::jthread thread_; // last: joins before the counters go away
};

// #479: reply waiting on both BusConnection::await_reply and ControlBusClient::exchange
// handles more than 32 queued messages ahead of the reply without losing or reordering signals.
TEST(BusBoundary, ReplyWaitingHandlesQueuedMessagesWithoutLosingOrReorderingSignals) {
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones});
    ASSERT_TRUE(service);
    EmittingPump pump{service.value(), "burst"};

    // 1) ControlBusClient::exchange with 48 DiagnosticEvent signals queued ahead of GetState.
    auto client = aa::ipc::ControlBusClient::connect(aa::ipc::ControlBusClient::Signals::subscribe);
    ASSERT_TRUE(client);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    // Drain the StateChanged + consumer_registered diagnostic emitted by RegisterConsumer.
    while (true) {
        auto drained = client.value().wait_signal(aa::core::Milliseconds{20});
        if (!drained.has_value()) {
            ASSERT_EQ(drained.error().code(), ErrorCode::timeout);
            break;
        }
    }

    constexpr std::uint64_t kBurstCount = 48;
    ASSERT_TRUE(pump.emit_through(kBurstCount));
    // Give the daemon a brief moment to deliver the burst into the client socket before GetState.
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    const auto state = client.value().get_state();
    ASSERT_TRUE(state) << "GetState failed behind queued signals: "
                       << static_cast<int>(state.error().code());

    for (std::uint64_t expected = 1; expected <= kBurstCount; ++expected) {
        const auto sig = client.value().wait_signal(aa::core::Milliseconds{200});
        ASSERT_TRUE(sig) << "missing signal " << expected;
        EXPECT_EQ(sig.value().member, "DiagnosticEvent");
        EXPECT_EQ(sig.value().event, "burst");
        EXPECT_EQ(sig.value().subject, expected);
    }

    // 2) BusConnection::await_reply with 48 stale replies queued ahead of the awaited serial.
    auto raw_res = bus::BusConnection::connect_session();
    ASSERT_TRUE(raw_res);
    auto& raw = raw_res.value();
    auto owner = raw.get_name_owner(BusName{kReceiverName});
    ASSERT_TRUE(owner);
    for (int i = 0; i < 48; ++i) {
        bus::MessageWriter ping;
        ping.destination(kReceiverName)
            .path(kReceiverPath)
            .interface_name("org.custom.AndroidAutoReceiver1")
            .member("Ping")
            .body_signature("");
        ASSERT_TRUE(raw.send_message(bus::MessageType::method_call, ping));
    }
    bus::MessageWriter final_ping;
    final_ping.destination(kReceiverName)
        .path(kReceiverPath)
        .interface_name("org.custom.AndroidAutoReceiver1")
        .member("Ping")
        .body_signature("");
    const auto final_serial = raw.send_message(bus::MessageType::method_call, final_ping);
    ASSERT_TRUE(final_serial);
    const auto final_reply = raw.await_reply(final_serial.value(), owner.value());
    ASSERT_TRUE(final_reply) << "await_reply failed behind 48 queued replies: "
                             << static_cast<int>(final_reply.error().code());
    EXPECT_EQ(final_reply.value().type, bus::MessageType::method_return);
    EXPECT_EQ(final_reply.value().reply_serial, final_serial.value());
}

// #479: a trickling peer with data always available must not hold read_full
// open past its deadline.
TEST_F(SocketBoundary, TricklingPeerCannotHoldReadFullPastDeadline) {
    int pair[2]{-1, -1};
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair), 0);
    std::atomic<bool> stop{false};
    std::jthread trickler([&] {
        const std::uint8_t byte = 0x42;
        while (!stop.load(std::memory_order_relaxed)) {
            static_cast<void>(::send(pair[1], &byte, 1, MSG_NOSIGNAL));
            std::this_thread::sleep_for(std::chrono::microseconds{50});
        }
    });
    std::vector<std::uint8_t> buffer(256U * 1024U, 0);
    const auto start = std::chrono::steady_clock::now();
    const auto result =
        bus::bus_io::read_full(pair[0], buffer, start + std::chrono::milliseconds{50});
    const auto elapsed = std::chrono::steady_clock::now() - start;
    stop.store(true, std::memory_order_relaxed);
    trickler.join();
    ::close(pair[0]);
    ::close(pair[1]);
    ASSERT_FALSE(result.has_value());
    EXPECT_TRUE(result.error().code() == ErrorCode::timeout ||
                result.error().code() == ErrorCode::transport_io);
    EXPECT_LT(elapsed, std::chrono::milliseconds{250});
}

// #479 review: a subscribed ControlBusClient that never drains refuses new
// method calls BEFORE sending once the local signal queue lacks room for a
// call's worst-case parked signals, so refused calls never execute on the
// server, no signals are lost, and calls work again after draining.
TEST(BusBoundary, ClientRefusesExchangeBeforeSendingWhenSignalQueueHasNoRoom) {
    aa::ipc::test::SequencePairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    auto service = aa::ipc::ControlBusService::start(
        {static_cast<std::uint32_t>(::getuid())}, {ids, phones});
    ASSERT_TRUE(service);
    EmittingPump pump{service.value(), "flood"};

    auto client = aa::ipc::ControlBusClient::connect(aa::ipc::ControlBusClient::Signals::subscribe);
    ASSERT_TRUE(client);
    ASSERT_TRUE(client.value().register_consumer(BusName{kConsumerName}));
    // Drain initial registration signals so our burst sequence starts cleanly at 1.
    while (true) {
        auto drained = client.value().wait_signal(aa::core::Milliseconds{20});
        if (!drained.has_value()) {
            ASSERT_EQ(drained.error().code(), ErrorCode::timeout);
            break;
        }
    }

    // Emit 1,200 signals in batches without draining; each get_state() parks the
    // signals queued ahead of its reply until pending.size() + 512 > 1024.
    constexpr std::uint64_t kTotalSignals = 1200;
    constexpr std::uint64_t kBatchSize = 200;
    bool hit_queue_full = false;
    for (std::uint64_t sent = 0; sent < kTotalSignals; sent += kBatchSize) {
        ASSERT_TRUE(pump.emit_through(sent + kBatchSize));
        std::this_thread::sleep_for(std::chrono::milliseconds{30});
        const auto state = client.value().get_state();
        if (!state.has_value()) {
            ASSERT_EQ(state.error().code(), ErrorCode::transport_queue_full);
            hit_queue_full = true;
        }
    }
    ASSERT_TRUE(hit_queue_full) << "expected transport_queue_full once local signal queue filled";

    // A state-changing call while full must be refused BEFORE sending, so it never
    // reaches the receiver and projection stays stopped.
    const auto refused = client.value().start_projection();
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code(), ErrorCode::transport_queue_full);

    // Draining must deliver every single signal in order with zero loss.
    for (std::uint64_t expected = 1; expected <= kTotalSignals; ++expected) {
        const auto sig = client.value().wait_signal(aa::core::Milliseconds{500});
        ASSERT_TRUE(sig.has_value()) << "lost signal " << expected;
        EXPECT_EQ(sig.value().member, "DiagnosticEvent");
        EXPECT_EQ(sig.value().event, "flood");
        EXPECT_EQ(sig.value().subject, expected);
    }

    // The refused call never reached the receiver. Ask over the bus: the service's
    // own state() belongs to the pump thread.
    const auto before = client.value().get_state();
    ASSERT_TRUE(before.has_value()) << to_string(before.error().code());
    EXPECT_EQ(before.value().projection, ProjectionState::stopped);

    // Once drained, calls succeed again.
    const auto started = client.value().start_projection();
    ASSERT_TRUE(started.has_value()) << to_string(started.error().code());
    const auto after = client.value().get_state();
    ASSERT_TRUE(after.has_value()) << to_string(after.error().code());
    EXPECT_EQ(after.value().projection, ProjectionState::projecting);
}
