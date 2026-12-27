// SPDX-License-Identifier: GPL-3.0-or-later
// Task 27 pairing flow across a real private bus: RequestAddPhone and
// ConfirmPhonePairing are dispatched with the daemon-stamped sender through
// the task-21 call boundary, and the trust store only changes when the same
// one-time request id is confirmed. Unauthorized callers never modify it.
#include <aa/ipc/BusPeerLookup.hpp>
#include <aa/ipc/ControlBusClient.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/ipc/ControlDispatcher.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/trust/PairingPolicy.hpp>
#include <aa/trust/Store.hpp>

#include "../../src/ipc/dbus_adapter/BusConnection.hpp"
#include "../dbus/fakes.hpp"
#include "confirm_settled.hpp"
#include "fakes.hpp"
#include "syscall_faults.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace {

namespace trust = aa::trust;
namespace test = aa::trust::test;
using aa::ErrorCode;
using aa::ipc::BusName;
using aa::ipc::BusPeerLookup;
using aa::ipc::ControlDispatcher;
using aa::ipc::ControlService;
using aa::ipc::ControlServiceConfig;
using aa::ipc::ControlServiceDeps;
namespace bus = aa::ipc::dbus_adapter;

constexpr const char* kReceiverName = "org.custom.AndroidAutoReceiver";
constexpr const char* kReceiverPath = "/org/custom/AndroidAutoReceiver";
constexpr const char* kConsumerName = "org.custom.AndroidAutoReceiverTest.Consumer";

struct TrustBus final {
    test::TempStoreDir dir{};
    trust::ApprovedPhoneStore store{dir.file()};
    test::ManualClock clock{};
    trust::PairingPolicy policy{store, clock};
    std::optional<bus::BusConnection> server{};
    std::optional<bus::BusConnection> client{};
    BusPeerLookup lookup{};
    aa::ipc::test::RecordingEventSink events{};
    aa::ipc::test::SequencePairingIds ids{};
    std::unique_ptr<ControlService> service{};
    std::unique_ptr<ControlDispatcher> dispatcher{};

    void start() {
        static_cast<void>(store.load());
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
            ControlServiceDeps{lookup, events, ids, policy});
        dispatcher = std::make_unique<ControlDispatcher>(*service);
    }
};

[[nodiscard]] aa::core::Result<bus::ParsedMessage> round_trip(
    TrustBus& bus_state, std::string_view member, const bus::MessageWriter& body_writer) {
    bus::MessageWriter call = body_writer;
    call.destination(kReceiverName).path(kReceiverPath).interface_name(
        "org.custom.AndroidAutoReceiver1").member(member);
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
        return aa::Error{ErrorCode::ipc_malformed_request};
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

[[nodiscard]] std::string confirm_settled(TrustBus& bus_state, const bus::MessageWriter& request) {
    return test::confirm_over_bus([&](std::string_view member) -> std::pair<std::string, std::string> {
        const auto reply = round_trip(bus_state, member, request);
        if (!reply) return {"no reply", ""};
        if (reply.value().type != bus::MessageType::method_return) return {reply.value().error_name, ""};
        if (reply.value().signature != "s") return {};
        return {"", std::string{bus::Cursor(reply.value().body).read_string().value()}};
    });
}

void register_consumer(TrustBus& bus_state) {
    bus::MessageWriter register_body;
    register_body.body_signature("s").put_string(kConsumerName);
    const auto registered = round_trip(bus_state, "RegisterConsumer", register_body);
    ASSERT_TRUE(registered.has_value());
    ASSERT_EQ(registered.value().type, bus::MessageType::method_return);
}

TEST(TrustBusFlow, ApproveOnceOverTheWireThenForget) {
    TrustBus bus_state;
    bus_state.start();
    register_consumer(bus_state);

    bus_state.policy.note_candidate(trust::TransportIdentity{test::kWired});
    bus::MessageWriter empty;
    empty.body_signature("");
    const auto requested = round_trip(bus_state, "RequestAddPhone", empty);
    ASSERT_TRUE(requested.has_value());
    ASSERT_EQ(requested.value().type, bus::MessageType::method_return);
    const std::uint64_t request_id = parse_u64(requested.value());

    ASSERT_TRUE(bus_state.store.phones().empty());

    bus::MessageWriter confirm;
    confirm.body_signature("t").put_u64(request_id);
    ASSERT_EQ(confirm_settled(bus_state, confirm), "approved");

    const auto identity = test::identity_of(trust::TransportIdentity{test::kWired});
    EXPECT_EQ(bus_state.store.lookup(identity), trust::Decision::approved);
    ASSERT_EQ(bus_state.store.phones().size(), 1U);

    bus::MessageWriter forget;
    forget.body_signature("t").put_u64(bus_state.store.phones()[0].phone_id.value);
    const auto forgotten = round_trip(bus_state, "ForgetPhone", forget);
    ASSERT_TRUE(forgotten.has_value());
    ASSERT_EQ(forgotten.value().type, bus::MessageType::error_reply);
    bus::Cursor forget_error{forgotten.value().body};
    ASSERT_EQ(forget_error.read_string().value(), aa::Error{ErrorCode::helper_unavailable}.message());
    EXPECT_EQ(bus_state.service->pending_revocations(), 1U);
    EXPECT_EQ(bus_state.store.lookup(identity), trust::Decision::unknown);
}

// #90: the disk stalls while a yes is being saved. The caller gets the typed
// interim error well inside its 2 s reply deadline, other calls are answered,
// and the outcome says approved only once the write has ended.
TEST(TrustBusFlow, ConfirmOnAStalledDiskAnswersApprovalPending) {
    using namespace std::chrono_literals;
    TrustBus bus_state;
    bus_state.start();
    register_consumer(bus_state);
    bus_state.policy.note_candidate(trust::TransportIdentity{test::kWired});
    bus::MessageWriter empty;
    empty.body_signature("");
    const auto requested = round_trip(bus_state, "RequestAddPhone", empty);
    ASSERT_TRUE(requested.has_value());
    bus::MessageWriter request;
    request.body_signature("t").put_u64(parse_u64(requested.value()));
    const auto outcome = [&] {
        const auto reply = round_trip(bus_state, "GetPairingOutcome", request);
        if (!reply || reply.value().type != bus::MessageType::method_return) return std::string{"error"};
        bus::Cursor body(reply.value().body);
        return std::string{body.read_string().value()};
    };

    test::faults::ScopedStall disk;
    const auto start = std::chrono::steady_clock::now();
    const auto confirmed = round_trip(bus_state, "ConfirmPhonePairing", request);
    ASSERT_TRUE(confirmed.has_value());
    ASSERT_EQ(confirmed.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(confirmed.value().error_name, "org.custom.AndroidAutoReceiver1.Error.ApprovalPending");
    const auto cancelled = round_trip(bus_state, "CancelPhonePairing", request);
    ASSERT_TRUE(cancelled.has_value());
    EXPECT_EQ(cancelled.value().error_name, "org.custom.AndroidAutoReceiver1.Error.ApprovalPending");
    EXPECT_EQ(outcome(), "pending");
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1500ms);

    disk.release();
    std::string settled = outcome();
    for (int turn = 0; settled == "pending" && turn < 1000; ++turn) {
        std::this_thread::sleep_for(5ms);
        settled = outcome();
    }
    EXPECT_EQ(settled, "approved");
    EXPECT_EQ(bus_state.store.phones().size(), 1U);
}

// A receiver that stops during such a write reports the result before its bus
// goes away, a failed one too, and stays long enough for a client that polls.
// At the limit it gives up, and the result stays unknown instead of wrong.
TEST(TrustBusFlow, StopDuringAStalledApprovalReportsItsResult) {
    using namespace std::chrono_literals;
    struct Case { test::faults::Fault fault; std::chrono::milliseconds stall, limit; std::string outcome; };
    for (const auto& run : {Case{test::faults::Fault::none, 700ms, 10s, "approved"},
                            Case{test::faults::Fault::temp_fsync, 700ms, 10s, "failed"},
                            Case{test::faults::Fault::none, 2s, 300ms, "pending"}}) {
        SCOPED_TRACE(run.outcome);
        test::TempStoreDir dir;
        trust::ApprovedPhoneStore store{dir.file()};
        ASSERT_TRUE(store.load().has_value());
        test::ManualClock clock;
        std::optional<trust::PairingPolicy> policy{std::in_place, store, clock};
        policy->note_candidate(trust::TransportIdentity{test::kWired});
        aa::ipc::test::SequencePairingIds ids;
        auto receiver = aa::ipc::ControlBusService::start({static_cast<std::uint32_t>(::getuid())}, {ids, *policy});
        ASSERT_TRUE(receiver.has_value());
        auto client = aa::ipc::ControlBusClient::connect();
        ASSERT_TRUE(client.has_value());

        const test::faults::ScopedFault armed{run.fault};
        test::faults::ScopedStall disk;
        std::atomic<bool> confirmed{false};
        std::string last = "none";
        std::thread consumer([&] {
            (void)client.value().register_consumer(BusName{kConsumerName});
            const auto id = client.value().request_add_phone();
            if (id) (void)client.value().confirm_phone_pairing(id.value());
            confirmed = true;
            while (id) {
                std::this_thread::sleep_for(100ms);
                const auto outcome = client.value().pairing_outcome(id.value());
                if (!outcome) break;
                last = outcome.value();
                if (last != "pending") break;
            }
        });
        while (!confirmed) (void)receiver.value().cycle(aa::core::Milliseconds{10});
        EXPECT_TRUE(receiver.value().service().approval_pending());
        disk.release_after(run.stall);
        const auto start = std::chrono::steady_clock::now();
        const bool reported = receiver.value().settle_approval([] { return true; }, run.limit);
        EXPECT_EQ(reported, run.outcome != "pending");
        if (!reported) {
            EXPECT_LT(std::chrono::steady_clock::now() - start, 1500ms);
        }
        receiver.value().close();
        policy.reset();
        if (!reported) {
            EXPECT_LT(std::chrono::steady_clock::now() - start, 1800ms) << "the policy waited for the disk";
        }
        consumer.join();
        EXPECT_EQ(last, run.outcome);
    }
}

TEST(TrustBusFlow, ExpiredConfirmOverTheWireIsRejectedNotPersisted) {
    TrustBus bus_state;
    bus_state.start();
    register_consumer(bus_state);

    bus_state.policy.note_candidate(trust::TransportIdentity{test::kWired});
    bus::MessageWriter empty;
    empty.body_signature("");
    const auto requested = round_trip(bus_state, "RequestAddPhone", empty);
    ASSERT_TRUE(requested.has_value());

    bus_state.clock.advance(
        aa::core::Milliseconds{trust::PairingPolicy::kConfirmWindow.count + 1});
    bus::MessageWriter confirm;
    confirm.body_signature("t").put_u64(parse_u64(requested.value()));
    const auto expired = round_trip(bus_state, "ConfirmPhonePairing", confirm);

    ASSERT_TRUE(expired.has_value());
    ASSERT_EQ(expired.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(expired.value().error_name, "org.custom.AndroidAutoReceiver1.Error.ConsumerRejected");
    bus::Cursor body(expired.value().body);
    const auto message = body.read_string();
    ASSERT_TRUE(message.has_value());
    EXPECT_EQ(message.value(), aa::Error{ErrorCode::ipc_consumer_rejected}.message());
    EXPECT_EQ(bus_state.policy.pending_count(), 0U);
    EXPECT_TRUE(bus_state.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(bus_state.dir.file()));
}

TEST(TrustBusFlow, UnregisteredAddPhoneOverTheWireLeavesStoreUnmodified) {
    TrustBus bus_state;
    bus_state.start();

    bus_state.policy.note_candidate(trust::TransportIdentity{test::kWired});
    bus::MessageWriter empty;
    empty.body_signature("");
    const auto denied = round_trip(bus_state, "RequestAddPhone", empty);

    ASSERT_TRUE(denied.has_value());
    ASSERT_EQ(denied.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(denied.value().error_name,
              "org.custom.AndroidAutoReceiver1.Error.ConsumerRejected");
    EXPECT_TRUE(bus_state.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(bus_state.dir.file()));
}

TEST(TrustBusFlow, ForgottenPhoneRejectsStaleConfirmOverTheWire) {
    TrustBus bus_state;
    bus_state.start();
    register_consumer(bus_state);

    const auto approved = bus_state.store.approve(trust::TransportIdentity{test::kWired});
    ASSERT_TRUE(approved.has_value());
    const aa::core::PhoneId saved{approved.value()};

    bus::MessageWriter empty;
    empty.body_signature("");
    bus_state.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto first = round_trip(bus_state, "RequestAddPhone", empty);
    ASSERT_TRUE(first.has_value());
    ASSERT_EQ(first.value().type, bus::MessageType::method_return);
    const std::uint64_t first_id = parse_u64(first.value());
    const auto second = round_trip(bus_state, "RequestAddPhone", empty);
    ASSERT_TRUE(second.has_value());
    ASSERT_EQ(second.value().type, bus::MessageType::method_return);
    const std::uint64_t second_id = parse_u64(second.value());
    bus_state.policy.note_candidate(trust::TransportIdentity{test::kWireless});
    const auto unrelated = round_trip(bus_state, "RequestAddPhone", empty);
    ASSERT_TRUE(unrelated.has_value());
    ASSERT_EQ(unrelated.value().type, bus::MessageType::method_return);
    const std::uint64_t unrelated_id = parse_u64(unrelated.value());

    bus::MessageWriter forget;
    forget.body_signature("t").put_u64(saved.value);
    const auto forgotten = round_trip(bus_state, "ForgetPhone", forget);
    ASSERT_TRUE(forgotten.has_value());
    ASSERT_EQ(forgotten.value().type, bus::MessageType::error_reply);
    bus::Cursor forget_error{forgotten.value().body};
    ASSERT_EQ(forget_error.read_string().value(), aa::Error{ErrorCode::helper_unavailable}.message());
    EXPECT_EQ(bus_state.service->pending_revocations(), 1U);

    bus::MessageWriter stale;
    stale.body_signature("t").put_u64(first_id);
    const auto stale_first = round_trip(bus_state, "ConfirmPhonePairing", stale);
    ASSERT_TRUE(stale_first.has_value());
    ASSERT_EQ(stale_first.value().type, bus::MessageType::error_reply);
    EXPECT_EQ(stale_first.value().error_name,
              "org.custom.AndroidAutoReceiver1.Error.ConsumerRejected");
    stale = bus::MessageWriter{};
    stale.body_signature("t").put_u64(second_id);
    const auto stale_second = round_trip(bus_state, "ConfirmPhonePairing", stale);
    ASSERT_TRUE(stale_second.has_value());
    ASSERT_EQ(stale_second.value().type, bus::MessageType::error_reply);

    bus::MessageWriter confirm_b;
    confirm_b.body_signature("t").put_u64(unrelated_id);
    ASSERT_EQ(confirm_settled(bus_state, confirm_b), "approved");

    std::vector<std::uint64_t> closed;
    for (const auto& event : bus_state.events.events) {
        if (const auto* pair = std::get_if<aa::ipc::PairingClosed>(&event)) {
            closed.push_back(pair->request.value);
        }
    }
    std::sort(closed.begin(), closed.end());
    EXPECT_EQ(closed, (std::vector<std::uint64_t>{first_id, second_id}));

    const auto identity_a = test::identity_of(trust::TransportIdentity{test::kWired});
    EXPECT_EQ(bus_state.store.lookup(identity_a), trust::Decision::unknown);

    trust::ApprovedPhoneStore reloaded{bus_state.dir.file()};
    ASSERT_TRUE(reloaded.load().has_value());
    EXPECT_EQ(reloaded.lookup(identity_a), trust::Decision::unknown);
    EXPECT_EQ(reloaded.lookup(test::identity_of(trust::TransportIdentity{test::kWireless})),
              trust::Decision::approved);
}

} // namespace
