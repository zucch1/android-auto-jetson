// SPDX-License-Identifier: GPL-3.0-or-later
// Task 27 control-flow integration (QA: "unauthorized AddPhone (wrong consumer
// / unregistered caller) is rejected and does NOT modify the store", and the
// approve-once flow driven by the same one-time request id): the store only
// changes when the registered active-session consumer confirms its own
// request, and forget rides the PhoneDirectory seam.
#include <aa/ipc/ControlService.hpp>
#include <aa/trust/PairingPolicy.hpp>
#include <aa/trust/Store.hpp>

#include "../dbus/fakes.hpp"
#include "confirm_settled.hpp"
#include "fakes.hpp"
#include "syscall_faults.hpp"
#include "../helper/confirmation_fixture.hpp"

#include <algorithm>
#include <vector>

#include <gtest/gtest.h>

namespace {

namespace trust = aa::trust;
namespace test = aa::trust::test;
using aa::ErrorCode;
using aa::ipc::BusName;
using aa::ipc::ControlService;
using aa::ipc::ControlServiceConfig;
using aa::ipc::ControlServiceDeps;

constexpr std::uint32_t kSessionUid = 1000;

struct Fixture final {
    test::TempStoreDir dir{};
    trust::ApprovedPhoneStore store{dir.file()};
    test::ManualClock clock{};
    trust::PairingPolicy policy{store, clock};
    aa::ipc::test::FakePeerCredentials credentials{};
    aa::ipc::test::RecordingEventSink events{};
    aa::ipc::test::SequencePairingIds ids{};
    ControlService service;

    Fixture()
        : service(ControlServiceConfig{kSessionUid},
                  ControlServiceDeps{credentials, events, ids, policy}) {
        static_cast<void>(store.load());
    }
};

TEST(ControlFlow, ApproveOnceThenReconnectAndForget) {
    Fixture f;
    const BusName connection{":1.10"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto request = f.service.request_add_phone(connection);
    ASSERT_TRUE(request.has_value());

    const auto before = f.store.lookup(test::identity_of(trust::TransportIdentity{test::kWired}));
    EXPECT_EQ(before, trust::Decision::unknown);

    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, connection, request.value()).has_value());
    const auto identity = test::identity_of(trust::TransportIdentity{test::kWired});
    EXPECT_EQ(f.store.lookup(identity), trust::Decision::approved);

    const auto& phones = f.store.phones();
    ASSERT_EQ(phones.size(), 1U);
    const auto listed = f.service.list_phones(connection);
    ASSERT_TRUE(listed.has_value());
    ASSERT_EQ(listed.value().size(), 1U);
    EXPECT_EQ(listed.value()[0].at("phone_id"), std::to_string(phones[0].phone_id.value));
    EXPECT_EQ(listed.value()[0].at("transport"), "wired");
    EXPECT_EQ(listed.value()[0].at("strength"), "serial-backed");
    EXPECT_TRUE(listed.value()[0].at("label").starts_with("id-"));
    EXPECT_EQ(listed.value()[0].at("label").find(test::kWired.usb_serial), std::string::npos);
    EXPECT_EQ(listed.value()[0].at("label").find(test::kWired.port_context), std::string::npos);
    const auto forgotten = f.service.forget_phone(connection, phones[0].phone_id);
    ASSERT_FALSE(forgotten); EXPECT_EQ(forgotten.error().code(), ErrorCode::helper_unavailable);
    EXPECT_EQ(f.service.pending_revocations(), 1U);
    EXPECT_EQ(f.store.lookup(identity), trust::Decision::unknown);
}

TEST(ControlFlow, UnregisteredCallerAddPhoneLeavesStoreUnmodified) {
    Fixture f;
    const BusName connection{":1.11"};
    f.credentials.add_connection(connection, kSessionUid);

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto denied = f.service.request_add_phone(connection);

    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
}

TEST(ControlFlow, WrongUidCallerAddPhoneLeavesStoreUnmodified) {
    Fixture f;
    const BusName connection{":1.12"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    const BusName intruder{":1.13"};
    f.credentials.add_connection(intruder, kSessionUid + 1);
    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto denied = f.service.request_add_phone(intruder);

    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
}

TEST(ControlFlow, StolenConsumerNameTearsDownBeforeUidGate) {
    // Owner-loss precedence (inherited from the hardened control service): an
    // intruder who steals the consumer name trips refresh_consumer_owner() ->
    // teardown() before the UID gate, so the call is rejected as
    // ipc_consumer_rejected and the store stays unmodified.
    Fixture f;
    const BusName connection{":1.15"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    const BusName intruder{":1.16"};
    f.credentials.add_connection(intruder, kSessionUid + 1);
    f.credentials.set_owner(consumer_name, intruder);
    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto denied = f.service.request_add_phone(intruder);

    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
}

TEST(ControlFlow, UnownedConsumerNameAddPhoneLeavesStoreUnmodified) {
    Fixture f;
    const BusName connection{":1.14"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, BusName{":1.99"});
    const auto registered = f.service.register_consumer(connection, consumer_name);
    ASSERT_FALSE(registered.has_value());

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto denied = f.service.request_add_phone(connection);

    ASSERT_FALSE(denied.has_value());
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
}

TEST(ControlFlow, RequestWithoutCandidateIsRejectedAndStoreUnmodified) {
    Fixture f;
    const BusName connection{":1.15"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    const auto denied = f.service.request_add_phone(connection);

    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().code(), ErrorCode::trust_unknown_phone);
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
}

TEST(ControlFlow, ExpiredConfirmIsRejectedAndNotPersisted) {
    Fixture f;
    const BusName connection{":1.16"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto request = f.service.request_add_phone(connection);
    ASSERT_TRUE(request.has_value());

    f.clock.advance(aa::core::Milliseconds{
        trust::PairingPolicy::kConfirmWindow.count + 1});
    const auto expired = aa::trust::test::confirm_settled(f.service, connection, request.value());

    ASSERT_FALSE(expired.has_value());
    EXPECT_EQ(expired.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(f.policy.pending_count(), 0U);
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
    EXPECT_FALSE(f.service.pairing_window_open());
}

TEST(ControlFlow, CancelledPairingLeavesStoreUnmodified) {
    Fixture f;
    const BusName connection{":1.17"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto request = f.service.request_add_phone(connection);
    ASSERT_TRUE(request.has_value());
    ASSERT_TRUE(f.service.cancel_phone_pairing(connection, request.value()).has_value());

    const auto late = aa::trust::test::confirm_settled(f.service, connection, request.value());
    ASSERT_FALSE(late.has_value());
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
}

TEST(ControlFlow, UnregisterClosesPendingWithoutTouchingStore) {
    Fixture f;
    const BusName connection{":1.18"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    ASSERT_TRUE(f.service.request_add_phone(connection).has_value());
    ASSERT_TRUE(f.service.unregister_consumer(connection).has_value());

    EXPECT_EQ(f.policy.pending_count(), 0U);
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
}

TEST(ControlFlow, ExpiredRequestsReleaseGateCapacity) {
    Fixture f;
    const BusName connection{":1.19"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    std::vector<aa::core::PairingRequestId> expired;
    for (std::size_t index = 0; index < trust::PairingPolicy::kMaxPending; ++index) {
        const auto request = f.service.request_add_phone(connection);
        ASSERT_TRUE(request.has_value());
        expired.push_back(request.value());
    }
    const auto blocked = f.service.request_add_phone(connection);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(blocked.error().code(), ErrorCode::ipc_queue_full);

    f.clock.advance(aa::core::Milliseconds{
        trust::PairingPolicy::kConfirmWindow.count + 1});
    f.policy.note_candidate(trust::TransportIdentity{test::kWireless});
    const auto fresh = f.service.request_add_phone(connection);
    ASSERT_TRUE(fresh.has_value());

    std::vector<aa::core::PairingRequestId> closed;
    for (const auto& event : f.events.events) {
        if (const auto* pair = std::get_if<aa::ipc::PairingClosed>(&event)) {
            closed.push_back(pair->request);
        }
    }
    std::sort(expired.begin(), expired.end(),
              [](aa::core::PairingRequestId left, aa::core::PairingRequestId right) {
                  return left.value < right.value;
              });
    std::sort(closed.begin(), closed.end(),
              [](aa::core::PairingRequestId left, aa::core::PairingRequestId right) {
                  return left.value < right.value;
              });
    EXPECT_EQ(closed, expired);  // exactly one PairingClosed per expired id
    EXPECT_EQ(f.policy.pending_count(), 1U);
    EXPECT_TRUE(f.store.phones().empty());

    for (const auto request : expired) {
        const auto confirm = aa::trust::test::confirm_settled(f.service, connection, request);
        ASSERT_FALSE(confirm.has_value());
    }
    EXPECT_TRUE(f.store.phones().empty());
    EXPECT_FALSE(std::filesystem::exists(f.dir.file()));
}

[[nodiscard]] std::vector<aa::core::PairingRequestId> closed_requests(const Fixture& f) {
    std::vector<aa::core::PairingRequestId> closed;
    for (const auto& event : f.events.events) {
        if (const auto* pair = std::get_if<aa::ipc::PairingClosed>(&event)) {
            closed.push_back(pair->request);
        }
    }
    std::sort(closed.begin(), closed.end(),
              [](aa::core::PairingRequestId left, aa::core::PairingRequestId right) {
                  return left.value < right.value;
              });
    return closed;
}

TEST(ControlFlow, ForgetPhoneInvalidatesPendingClosesGateOnceAndSparesUnrelated) {
    Fixture f;
    const BusName connection{":1.20"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    const auto approved = f.store.approve(trust::TransportIdentity{test::kWired});
    ASSERT_TRUE(approved.has_value());
    const aa::core::PhoneId saved{approved.value()};

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto first = f.service.request_add_phone(connection);
    const auto second = f.service.request_add_phone(connection);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(second.has_value());
    f.policy.note_candidate(trust::TransportIdentity{test::kWireless});
    const auto unrelated = f.service.request_add_phone(connection);
    ASSERT_TRUE(unrelated.has_value());

    const auto forgotten = f.service.forget_phone(connection, saved);
    ASSERT_FALSE(forgotten); EXPECT_EQ(forgotten.error().code(), ErrorCode::helper_unavailable);
    EXPECT_EQ(f.service.pending_revocations(), 1U);

    const auto stale_first = aa::trust::test::confirm_settled(f.service, connection, first.value());
    ASSERT_FALSE(stale_first.has_value());
    const auto stale_second = aa::trust::test::confirm_settled(f.service, connection, second.value());
    ASSERT_FALSE(stale_second.has_value());

    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, connection, unrelated.value()).has_value());

    std::vector<aa::core::PairingRequestId> expected{first.value(), second.value()};
    std::sort(expected.begin(), expected.end(),
              [](aa::core::PairingRequestId left, aa::core::PairingRequestId right) {
                  return left.value < right.value;
              });
    EXPECT_EQ(closed_requests(f), expected);

    const auto identity_a = test::identity_of(trust::TransportIdentity{test::kWired});
    const auto identity_b = test::identity_of(trust::TransportIdentity{test::kWireless});
    EXPECT_EQ(f.store.lookup(identity_a), trust::Decision::unknown);

    trust::ApprovedPhoneStore reloaded{f.dir.file()};
    ASSERT_TRUE(reloaded.load().has_value());
    EXPECT_EQ(reloaded.lookup(identity_a), trust::Decision::unknown);
    EXPECT_EQ(reloaded.lookup(identity_b), trust::Decision::approved);
}

TEST(ControlFlow, ForgottenPhoneCanBeRequestedAndApprovedAgain) {
    Fixture f;
    const BusName connection{":1.21"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    const auto approved = f.store.approve(trust::TransportIdentity{test::kWired});
    ASSERT_TRUE(approved.has_value());
    const auto forgotten = f.service.forget_phone(connection, approved.value());
    ASSERT_FALSE(forgotten); EXPECT_EQ(forgotten.error().code(), ErrorCode::helper_unavailable);
    EXPECT_EQ(f.service.pending_revocations(), 1U);

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto fresh = f.service.request_add_phone(connection);
    ASSERT_TRUE(fresh.has_value());
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, connection, fresh.value()).has_value());

    ASSERT_EQ(f.store.phones().size(), 1U);
    EXPECT_EQ(f.store.phones()[0].phone_id, aa::core::PhoneId{2});

    trust::ApprovedPhoneStore reloaded{f.dir.file()};
    ASSERT_TRUE(reloaded.load().has_value());
    EXPECT_EQ(reloaded.lookup(test::identity_of(trust::TransportIdentity{test::kWired})),
              trust::Decision::approved);
}

TEST(ControlFlow, ForgetUnknownOrZeroPhoneEmitsNoGateClosures) {
    Fixture f;
    const BusName connection{":1.22"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto request = f.service.request_add_phone(connection);
    ASSERT_TRUE(request.has_value());

    const auto unknown = f.service.forget_phone(connection, aa::core::PhoneId{42});
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(unknown.error().code(), ErrorCode::trust_unknown_phone);
    const auto zero = f.service.forget_phone(connection, aa::core::PhoneId{});
    ASSERT_FALSE(zero.has_value());
    EXPECT_EQ(zero.error().code(), ErrorCode::invalid_argument);

    EXPECT_TRUE(closed_requests(f).empty());
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, connection, request.value()).has_value());
}

TEST(ControlFlow, ForgetPreReplacementFailureEmitsNoGateClosures) {
    Fixture f;
    const BusName connection{":1.23"};
    const BusName consumer_name{"org.custom.ConsumerA"};
    f.credentials.add_connection(connection, kSessionUid);
    f.credentials.set_owner(consumer_name, connection);
    ASSERT_TRUE(f.service.register_consumer(connection, consumer_name).has_value());

    const auto approved = f.store.approve(trust::TransportIdentity{test::kWired});
    ASSERT_TRUE(approved.has_value());
    const aa::core::PhoneId saved{approved.value()};
    f.policy.note_candidate(trust::TransportIdentity{test::kWired});
    const auto request = f.service.request_add_phone(connection);
    ASSERT_TRUE(request.has_value());

    {
        const aa::trust::test::faults::ScopedFault fault{
            aa::trust::test::faults::Fault::renameat};
        const auto failed = f.service.forget_phone(connection, saved);
        ASSERT_FALSE(failed.has_value());
        EXPECT_EQ(failed.error().code(), ErrorCode::trust_store_io);
    }

    EXPECT_TRUE(closed_requests(f).empty());
    EXPECT_EQ(f.policy.pending_count(), 1U);
    EXPECT_EQ(f.store.lookup(test::identity_of(trust::TransportIdentity{test::kWired})),
              trust::Decision::approved);
    ASSERT_TRUE(aa::trust::test::confirm_settled(f.service, connection, request.value()).has_value());
}

TEST(ControlFlow, BoundDeadlineCheckedBeforeAndAfterHelperRpc) {
    // Exercise both expiry points with the same policy-owned clock.
    for (int expiry_point : {0, 1, 2}) {
        const bool during_rpc = expiry_point == 1;
        test::TempStoreDir dir;
        trust::ApprovedPhoneStore store{dir.file()};
        ASSERT_TRUE(store.load());
        test::ManualClock clock;
        trust::PairingPolicy policy{store, clock};
        aa::ipc::test::FakePeerCredentials credentials;
        aa::ipc::test::RecordingEventSink events;
        aa::ipc::test::SequencePairingIds ids;
        aa::helper::test::Bridge bridge{store};
        ControlService service{{kSessionUid}, {credentials, events, ids, policy, &bridge}};
        const BusName caller{":1.77"}, name{"org.custom.Consumer"};
        credentials.add_connection(caller, kSessionUid);
        credentials.set_owner(name, caller);
        ASSERT_TRUE(service.register_consumer(caller, name));
        policy.note_candidate(test::kWireless);
        const auto request = service.request_add_phone(caller);
        ASSERT_TRUE(request);
        auto expire = [&] { clock.advance(aa::core::Milliseconds{60'001}); };
        if (during_rpc) bridge.on_confirm = expire;
        else if (expiry_point == 0) expire();
        else policy.pairing_cancelled(request.value());
        bridge.cancel_result = aa::Error{ErrorCode::helper_unavailable};
        const auto result = aa::trust::test::confirm_settled(service, caller, request.value());
        ASSERT_FALSE(result);
        // Expired before the call: the expiry sweep (run on entry) already retired the request and
        // closed its gate, so confirm reports the gate rejection; zero helper confirmations either way.
        EXPECT_EQ(result.error().code(), expiry_point == 2 ? ErrorCode::trust_unknown_phone :
                  expiry_point == 0 ? ErrorCode::ipc_consumer_rejected : ErrorCode::session_pairing_timeout);
        EXPECT_EQ(bridge.confirmations, during_rpc ? 1 : 0);
        EXPECT_EQ(bridge.cancellations, 1);
        EXPECT_EQ(service.pending_revocations(), 1U);
        service.refresh_consumer_owner();
        EXPECT_EQ(service.pending_revocations(), 0U);
        ASSERT_EQ(bridge.retirement_batches.size(), 1U);
        EXPECT_EQ(bridge.retirement_batches[0][0].request, request.value());
        EXPECT_TRUE(store.phones().empty());
        EXPECT_FALSE(std::filesystem::exists(dir.file()));
        EXPECT_FALSE(policy.has_pending(request.value()));
        EXPECT_FALSE(service.pairing_window_open());
        EXPECT_EQ(std::count_if(events.events.begin(), events.events.end(), [](const auto& event) {
            return std::holds_alternative<aa::ipc::PairingClosed>(event);
        }), 1);
    }
}

TEST(ControlFlow, ListApprovedPhonesRedactsAllTransportsAndFailsClosedOnUnusableStore) {
    test::TempStoreDir dir;
    trust::ApprovedPhoneStore unloaded{dir.file()};
    const auto unusable = trust::list_approved_phones(unloaded);
    ASSERT_FALSE(unusable.has_value());
    EXPECT_EQ(unusable.error().code(), ErrorCode::trust_store_io);

    trust::ApprovedPhoneStore store{dir.file()};
    ASSERT_TRUE(store.load());
    const auto wired_id = store.approve(trust::TransportIdentity{test::kWired});
    const auto wireless_id = store.approve(trust::TransportIdentity{test::kWireless});
    const auto opaque_id = store.approve(trust::TransportIdentity{trust::OpaqueIdentity{"legacy-secret-key"}});
    ASSERT_TRUE(wired_id.has_value());
    ASSERT_TRUE(wireless_id.has_value());
    ASSERT_TRUE(opaque_id.has_value());

    const auto listed = trust::list_approved_phones(store);
    ASSERT_TRUE(listed.has_value());
    ASSERT_EQ(listed.value().size(), 3U);

    EXPECT_EQ(listed.value()[0].at("phone_id"), std::to_string(wired_id.value().value));
    EXPECT_EQ(listed.value()[0].at("transport"), "wired");
    EXPECT_EQ(listed.value()[0].at("strength"), "serial-backed");
    EXPECT_TRUE(listed.value()[0].at("label").starts_with("id-"));
    EXPECT_EQ(listed.value()[0].at("label").find(test::kWired.usb_serial), std::string::npos);
    EXPECT_EQ(listed.value()[0].at("label").find(test::kWired.port_context), std::string::npos);

    EXPECT_EQ(listed.value()[1].at("phone_id"), std::to_string(wireless_id.value().value));
    EXPECT_EQ(listed.value()[1].at("transport"), "wireless");
    EXPECT_EQ(listed.value()[1].at("strength"), "bond-backed");
    EXPECT_TRUE(listed.value()[1].at("label").starts_with("id-"));
    EXPECT_EQ(listed.value()[1].at("label").find(test::kWireless.bond_address), std::string::npos);
    EXPECT_EQ(listed.value()[1].at("label").find(test::kWireless.adapter), std::string::npos);

    EXPECT_EQ(listed.value()[2].at("phone_id"), std::to_string(opaque_id.value().value));
    EXPECT_EQ(listed.value()[2].at("transport"), "opaque");
    EXPECT_EQ(listed.value()[2].at("strength"), "opaque");
    EXPECT_TRUE(listed.value()[2].at("label").starts_with("id-"));
    EXPECT_EQ(listed.value()[2].at("label").find("legacy-secret-key"), std::string::npos);
}

} // namespace
