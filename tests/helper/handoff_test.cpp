// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/helper/SystemHelper.hpp>
#include <gtest/gtest.h>
namespace aa::helper {
namespace {
class HandoffIds final : public IdentityLookup {
public:
    std::uint64_t start{1};
    core::Result<ReceiverIdentity> resolve(const std::string& sender) override { return ReceiverIdentity{sender, 1000, 123, start, std::string(64, 'a')}; }
    core::Result<bool> name_has_owner(const std::string&) override { return true; }
};
class HandoffBackend final : public Backend {
public:
    bool live{true}, allowed{}, ready{}, waiting{}, confirmed{}; int snapshots{}, denies{};
    std::uint64_t handle{123}, rekeyed{};
    std::string address{"AA:BB:CC:DD:EE:FF"};
    HandoffFailure failed{HandoffFailure::none};
    std::function<void()> collecting;
    core::Result<State> apply(Action, std::uint32_t) override { return State::active; }
    void cleanup() noexcept override { live = false; }
    core::Result<State> reconnect_peer(std::uint64_t) override { return State::active; }
    core::Result<ObservedPeer> handoff() override { if (!live) return Error{ErrorCode::helper_rejected}; return ObservedPeer{handle, {address, "00:11:22:33:44:55"}}; }
    HandoffFailure handoff_failure() const override { return HandoffFailure::none; }
    bool handoff_confirmed() const override { return confirmed && live; }
    bool awaiting_link() override { return waiting; }
    core::Result<ApSnapshot> ap_snapshot() override { ++snapshots; if (collecting) collecting(); return ApSnapshot{{"ssid", "secret", "02:ab:cd:ef:01:23", "10.42.0.1", 5277, 1}}; }
    void fail_handoff(std::uint64_t captured, HandoffFailure reason) override {
        if (captured == handle && live) { live = false; failed = reason; }
    }
    bool snapshot_current(std::uint64_t generation) override { return generation == 1; }
    bool with_snapshot(std::uint64_t generation, const std::function<void()>& send) override {
        if (generation != 1) return false;
        send(); return true;
    }
    void rekey(std::uint64_t generation) override { rekeyed = generation; }
    core::Result<void> authorize_handoff(std::uint64_t handle, bool allow, bool listener_ready) override {
        if (handle != this->handle || !live) return Error{ErrorCode::helper_rejected};
        allowed = allow; ready = listener_ready; if (!allow) { ++denies; live = false; } return {};
    }
};
// #160: the wait diagnostic is its own member behind poll_handoff()'s source checks, and never
// changes PollBootstrapV1's local_failure (a 1.4 receiver rejects values above rebind).
TEST(HandoffAuthority, BootstrapWaitIsSourceCheckedAndLeavesPollFailureInItsV1Range) {
    HandoffIds ids; HandoffBackend backend; SystemHelper helper{ids, backend};
    backend.waiting = true; backend.live = false;
    EXPECT_FALSE(helper.bootstrap_wait(":1.2", {7, 0})) << "no lease: a source learns nothing";
    ASSERT_TRUE(helper.reconnect_peer(":1.2", 9));
    EXPECT_FALSE(helper.bootstrap_wait(":1.2", {0, 0}));
    EXPECT_FALSE(helper.bootstrap_wait(":1.2", {7, 3})) << "the empty reconnect lease admits no confirmation";
    const auto waiting = helper.bootstrap_wait(":1.2", {7, 0});
    ASSERT_TRUE(waiting);
    EXPECT_EQ(waiting.value(), BootstrapWait::no_bluetooth_link);
    EXPECT_EQ(helper.handoff_failure(":1.2"), HandoffFailure::none);
    EXPECT_LE(static_cast<std::uint32_t>(helper.handoff_failure(":1.2")), static_cast<std::uint32_t>(HandoffFailure::rebind));
    backend.waiting = false;
    EXPECT_EQ(helper.bootstrap_wait(":1.2", {7, 0}).value(), BootstrapWait::none);
    EXPECT_EQ(static_cast<std::uint32_t>(HandoffFailure::rebind), 14U) << "PollBootstrapV1's 1.4 range";
}
TEST(HandoffAuthority, ReconnectNeedsNoPendingAddPhoneAndOwnsExactSource) {
    HandoffIds ids; HandoffBackend backend; SystemHelper helper{ids, backend};
    ASSERT_TRUE(helper.reconnect_peer(":1.2", 9));
    ASSERT_TRUE(helper.poll_handoff(":1.2", {7, 0}));
    EXPECT_FALSE(helper.ap_credentials(":1.3", {7, 0}, 123));
    EXPECT_FALSE(helper.ap_credentials(":1.2", {8, 0}, 123));
    EXPECT_FALSE(helper.ap_credentials(":1.2", {7, 0}, 999));
    EXPECT_EQ(backend.snapshots, 0);
    EXPECT_TRUE(helper.ap_credentials(":1.2", {7, 0}, 123)); EXPECT_EQ(backend.snapshots, 1);
    EXPECT_FALSE(helper.authorize_handoff(":1.2", {8, 0}, 123, true, true));
    EXPECT_TRUE(helper.authorize_handoff(":1.2", {7, 0}, 123, true, true)); EXPECT_TRUE(backend.ready);
    ++ids.start; EXPECT_FALSE(helper.ap_credentials(":1.2", {7, 0}, 123));
}
// #481: a confirmed hand-off's reply skips the collection, never the owner, the binding or the fence.
TEST(HandoffAuthority, ConfirmedReplyUsesThePinnedSnapshotOnlyForItsOwnerAndOnlyThroughTheFence) {
    HandoffIds ids; HandoffBackend backend; SystemHelper helper{ids, backend};
    ASSERT_TRUE(helper.reconnect_peer(":1.2", 9)); ASSERT_TRUE(helper.poll_handoff(":1.2", {7, 0}));
    backend.confirmed = true;
    ASSERT_TRUE(helper.reply_credentials(":1.2", {7, 0}, 123)); EXPECT_EQ(backend.snapshots, 1) << "nothing pinned yet";
    ASSERT_TRUE(helper.reply_credentials(":1.2", {7, 0}, 123)); EXPECT_EQ(backend.snapshots, 1);
    EXPECT_TRUE(helper.ap_credentials(":1.2", {7, 0}, 123)); EXPECT_EQ(backend.snapshots, 2) << "the phone's path collects";
    EXPECT_FALSE(helper.reply_credentials(":1.3", {7, 0}, 123));
    EXPECT_FALSE(helper.reply_credentials(":1.2", {8, 0}, 123));
    EXPECT_FALSE(helper.reply_credentials(":1.2", {7, 0}, 999));
    int sends{};
    const auto send = [&] { return helper.transmit_snapshot(":1.2", {{7, 0}, 123, 1}, [&] { ++sends; }); };
    EXPECT_TRUE(send()); EXPECT_EQ(sends, 1);
    // A phone lost after the pinned snapshot was read gets nothing, and the pin goes with it.
    ASSERT_TRUE(helper.reply_credentials(":1.2", {7, 0}, 123)); backend.live = false;
    EXPECT_FALSE(send()); EXPECT_EQ(sends, 1);
    EXPECT_FALSE(helper.reply_credentials(":1.2", {7, 0}, 123));
}
TEST(HandoffAuthority, RetiredHandleAndDenyCannotFetchSecrets) {
    HandoffIds ids; HandoffBackend backend; SystemHelper helper{ids, backend};
    ASSERT_TRUE(helper.reconnect_peer(":1.2", 9)); ASSERT_TRUE(helper.poll_handoff(":1.2", {7, 0}));
    ASSERT_TRUE(helper.authorize_handoff(":1.2", {7, 0}, 123, false, false));
    EXPECT_EQ(backend.denies, 1); EXPECT_FALSE(helper.ap_credentials(":1.2", {7, 0}, 123));
    backend.live = true; ASSERT_TRUE(helper.invalidate(":1.2", {7, 0}));
    EXPECT_FALSE(helper.ap_credentials(":1.2", {7, 0}, 123)); EXPECT_EQ(backend.snapshots, 0);
}
TEST(HandoffAuthority, ReplacementRetiresOnlyDeadHandleAndNeedsFreshAuthorization) {
    // Given: an authorized binding whose bootstrap is denied, with admission still open.
    HandoffIds ids; HandoffBackend backend; SystemHelper helper{ids, backend};
    ASSERT_TRUE(helper.reconnect_peer(":1.2", 9)); ASSERT_TRUE(helper.poll_handoff(":1.2", {7, 0}));
    ASSERT_TRUE(helper.ap_credentials(":1.2", {7, 0}, 123));
    ASSERT_TRUE(helper.authorize_handoff(":1.2", {7, 0}, 123, false, false));
    backend.handle = 456; backend.live = true; backend.allowed = false;
    // When: a fresh accepted socket is polled without reopening admission.
    const auto replacement = helper.poll_handoff(":1.2", {7, 0});
    // Then: old authority stays invalid and the replacement needs its own allow.
    ASSERT_TRUE(replacement); EXPECT_EQ(replacement.value().handle, 456U);
    EXPECT_FALSE(helper.ap_credentials(":1.2", {7, 0}, 123)); EXPECT_FALSE(backend.allowed);
    EXPECT_TRUE(helper.ap_credentials(":1.2", {7, 0}, 456));
    EXPECT_TRUE(helper.authorize_handoff(":1.2", {7, 0}, 456, true, true)); EXPECT_TRUE(backend.allowed);
}
TEST(HandoffAuthority, DelayedOldCollectionCannotRetireReplacementOrEraseItsSnapshot) {
    // Given A's collection reenters after B has replaced its exact handle.
    HandoffIds ids; HandoffBackend backend; SystemHelper helper{ids, backend};
    ASSERT_TRUE(helper.reconnect_peer(":1.2", 9)); ASSERT_TRUE(helper.poll_handoff(":1.2", {7, 0}));
    backend.collecting = [&] {
        backend.handle = 456;
        EXPECT_TRUE(helper.poll_handoff(":1.2", {7, 0}));
    };
    // When A's delayed validation returns.
    EXPECT_FALSE(helper.ap_credentials(":1.2", {7, 0}, 123));
    backend.collecting = {};
    // Then B remains usable and cannot be denied through A.
    EXPECT_TRUE(helper.ap_credentials(":1.2", {7, 0}, 456));
    EXPECT_FALSE(helper.authorize_handoff(":1.2", {7, 0}, 123, false, false));
    EXPECT_TRUE(helper.authorize_handoff(":1.2", {7, 0}, 456, true, true));
}
// Activation binding: generation 1's PSK goes over RFCOMM to phone A only.
struct ActivationBinding : ::testing::Test {
    HandoffIds ids; HandoffBackend backend; SystemHelper helper{ids, backend};
    int sends{};
    bool transmit(std::uint64_t handle) {
        return helper.transmit_snapshot(":1.2", {{7, 0}, handle, 1}, [this] { ++sends; });
    }
    void handoff(std::uint64_t handle, const char* address) {
        backend.handle = handle; backend.address = address; backend.live = true;
        backend.failed = HandoffFailure::none;
        ASSERT_TRUE(helper.reconnect_peer(":1.2", 9)); ASSERT_TRUE(helper.poll_handoff(":1.2", {7, 0}));
    }
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(handoff(123, "AA:BB:CC:DD:EE:FF"));
        ASSERT_TRUE(helper.ap_credentials(":1.2", {7, 0}, 123));
        ASSERT_TRUE(transmit(123)); ASSERT_EQ(sends, 1);
    }
};
TEST_F(ActivationBinding, SecondPhoneOnBoundActivationIsRefusedAndRekeys) {
    // Given generation 1 bound to A; when approved B hands off on the same activation.
    ASSERT_NO_FATAL_FAILURE(handoff(456, "11:22:33:44:55:66"));
    // Then B gets no credentials, fails as rebind, and the activation is replaced.
    EXPECT_FALSE(helper.ap_credentials(":1.2", {7, 0}, 456));
    EXPECT_EQ(backend.failed, HandoffFailure::rebind);
    EXPECT_EQ(backend.rekeyed, 1U);
    EXPECT_EQ(sends, 1);
}
TEST_F(ActivationBinding, FenceRefusesSecondPhoneEvenAfterValidation) {
    // Given B validated before the fence; when its credential send reaches the fence.
    ASSERT_NO_FATAL_FAILURE(handoff(456, "11:22:33:44:55:66"));
    // Then no bytes leave for B and the activation is replaced.
    EXPECT_FALSE(transmit(456));
    EXPECT_EQ(sends, 1);
    EXPECT_EQ(backend.failed, HandoffFailure::rebind);
    EXPECT_EQ(backend.rekeyed, 1U);
}
TEST_F(ActivationBinding, SamePhoneReconnectKeepsActivation) {
    // When A reconnects on the same activation, then it is served without a rekey.
    ASSERT_NO_FATAL_FAILURE(handoff(789, "AA:BB:CC:DD:EE:FF"));
    EXPECT_TRUE(helper.ap_credentials(":1.2", {7, 0}, 789));
    EXPECT_TRUE(transmit(789));
    EXPECT_EQ(sends, 2);
    EXPECT_EQ(backend.rekeyed, 0U);
}
}
}
