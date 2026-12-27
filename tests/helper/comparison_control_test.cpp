// SPDX-License-Identifier: GPL-3.0-or-later
#include "confirmation_fixture.hpp"
#include <aa/app/WirelessConfirmation.hpp>
#include "../trust/confirm_settled.hpp"
#include "../trust/syscall_faults.hpp"

#include <atomic>
#include <thread>

std::chrono::steady_clock::time_point real_steady_now() noexcept
    asm("__real__ZNSt6chrono3_V212steady_clock3nowEv");

namespace {
// The real clock plus an offset the test moves. It must keep running: an approval waits
// for its write against it (#90), and a timed wait on a frozen clock never ends.
struct ComparisonClock final {
    static inline ComparisonClock* active{};
    // Atomic: the approval's write worker reads it while a test moves it.
    struct Now final {
        std::atomic<std::chrono::steady_clock::rep> offset{0};
        operator std::chrono::steady_clock::time_point() const {
            return real_steady_now() + std::chrono::steady_clock::duration{offset.load()};
        }
        Now& operator+=(std::chrono::steady_clock::duration step) {
            offset.fetch_add(step.count());
            return *this;
        }
    } now;
    std::atomic<int> reads_until_expiry{-1};
    int expiry_transitions{};
    ComparisonClock() { active = this; }
    ~ComparisonClock() { active = nullptr; }
};
}

std::chrono::steady_clock::time_point wrapped_steady_now() noexcept
    asm("__wrap__ZNSt6chrono3_V212steady_clock3nowEv");
std::chrono::steady_clock::time_point wrapped_steady_now() noexcept {
    auto* clock = ComparisonClock::active;
    if (!clock) return real_steady_now();
    if (clock->reads_until_expiry == 0) {
        clock->now += std::chrono::seconds{60};
        clock->reads_until_expiry = -1;
        ++clock->expiry_transitions;
    } else if (clock->reads_until_expiry > 0) {
        --clock->reads_until_expiry;
    }
    return clock->now;
}

namespace {
using namespace aa;
class ComparisonControl : public helper::test::HelperConfirmation {
protected:
    void SetUp() override {
        HelperConfirmation::SetUp();
        bridge.prepared = helper::PeerIdentity{"02:00:00:00:00:01", "02:00:00:00:00:AA"};
        bridge.comparison_required = true;
        bridge.challenge = helper::PairingComparison{79, 42, *bridge.prepared};
    }
    void expect_empty() {
        EXPECT_TRUE(store.phones().empty()); EXPECT_EQ(phones.pending_count(), 0U);
        trust::ApprovedPhoneStore reopened{directory / "store"}; ASSERT_TRUE(reopened.load());
        EXPECT_TRUE(reopened.phones().empty());
        EXPECT_TRUE(std::any_of(events.events.begin(), events.events.end(), [](const auto& event) {
            const auto* diagnostic = std::get_if<ipc::DiagnosticEmitted>(&event);
            return diagnostic && (diagnostic->event == "pairing_comparison_rejected" ||
                diagnostic->event == "pairing_closed" || diagnostic->event == "pairing_expired" ||
                diagnostic->event == "consumer_owner_lost" || diagnostic->event == "consumer_unregistered" ||
                diagnostic->event == "pairing_snapshot_invalidated" || diagnostic->event == "pairing_helper_failed");
        }));
    }
    core::PairingRequestId enroll() {
        const auto request = control.request_add_phone(caller);
        EXPECT_TRUE(request);
        if (!request) return {};
        EXPECT_TRUE(control.confirm_phone_pairing(caller, request.value()));
        return request.value();
    }
};
TEST_F(ComparisonControl, UnseenNumberCannotBeApprovedByEnrollmentConfirmation) {
    // Given: a pending identity and an open enrollment, but no number retrieved.
    const auto request = enroll();
    // When: the consumer tries to approve the challenge without presenting it.
    EXPECT_FALSE(control.respond_pairing_comparison(caller, request, {79, true}));
    // Then: nothing reaches the helper response seam and store semantics stay intact.
    EXPECT_EQ(bridge.responses, 0); EXPECT_TRUE(store.phones().empty());
}
TEST_F(ComparisonControl, RetrievedNumberHasSixDigitsAndBindsOriginalSnapshot) {
    const auto request = enroll();
    phones.note_candidate(trust::WirelessIdentity{"other", "adapter"});
    const auto challenge = control.pairing_comparison(caller, request);
    ASSERT_TRUE(challenge);
    EXPECT_EQ(challenge.value().at("comparison"), "000042");
    EXPECT_EQ(challenge.value().at("address"), bridge.prepared->address);
}
TEST_F(ComparisonControl, ExpiryDuringFinalConsumerReconciliationReturnsNoChallenge) {
    // Given: a live enrollment; keep the initial reconciliation and both validations live.
    ComparisonClock clock;
    const auto request = enroll();
    clock.reads_until_expiry = 3;

    // When: the final require_consumer() reads exactly the enrollment deadline.
    const auto challenge = control.pairing_comparison(caller, request);

    // Then: expiry closes enrollment without returning or presenting a challenge.
    ASSERT_FALSE(challenge);
    EXPECT_EQ(challenge.error().code(), ErrorCode::trust_rejected);
    EXPECT_EQ(clock.expiry_transitions, 1);
    EXPECT_EQ(bridge.cancellations, 1);
    EXPECT_EQ(count_closed(), 1U);
    EXPECT_EQ(control.state().consumer.value, 1U);
    EXPECT_EQ(bridge.teardowns, 0);
    EXPECT_EQ(bridge.responses, 0);
}
TEST_F(ComparisonControl, ExpiryDuringFinalConsumerReconciliationCannotApproveChallenge) {
    // Given: a presented challenge; keep initial response validation live.
    ComparisonClock clock;
    const auto request = enroll();
    ASSERT_TRUE(control.pairing_comparison(caller, request));
    clock.reads_until_expiry = 3;

    // When: the final require_consumer() expires enrollment before answering.
    const auto responded = control.respond_pairing_comparison(caller, request, {79, true});

    // Then: no acceptance reaches the helper and enrollment closes without consumer teardown.
    ASSERT_FALSE(responded);
    EXPECT_EQ(responded.error().code(), ErrorCode::trust_rejected);
    EXPECT_EQ(clock.expiry_transitions, 1);
    EXPECT_EQ(bridge.responses, 0);
    EXPECT_EQ(count_closed(), 1U);
    EXPECT_EQ(control.state().consumer.value, 1U);
    EXPECT_EQ(bridge.teardowns, 0);
}
TEST_F(ComparisonControl, ProductionWirelessConfirmationForwardsComparison) {
    // Given: the production receiver adapter and control service share the same fixture consumer.
    app::WirelessConfirmation adapter{bridge, [] { return false; }, [](core::ConsumerId) {}};
    ipc::ControlService production{{1000}, {credentials, events, ids, phones, &adapter}};
    ASSERT_TRUE(production.register_consumer(caller, name));
    const auto request = production.request_add_phone(caller);
    ASSERT_TRUE(request);
    ASSERT_TRUE(production.confirm_phone_pairing(caller, request.value()));

    // When: the consumer retrieves and accepts through the production adapter.
    const auto challenge = production.pairing_comparison(caller, request.value());
    ASSERT_TRUE(challenge);
    const auto responded = production.respond_pairing_comparison(caller, request.value(), {79, true});

    // Then: both calls reach the helper bridge exactly once.
    EXPECT_TRUE(responded);
    EXPECT_EQ(challenge.value().at("comparison"), "000042");
    EXPECT_EQ(bridge.responses, 1);
    EXPECT_TRUE(bridge.response.accept);
}
TEST_F(ComparisonControl, ExplicitHumanResponseIsBoundAndConsumedOnce) {
    const auto request = enroll();
    ASSERT_TRUE(control.pairing_comparison(caller, request));
    EXPECT_TRUE(control.respond_pairing_comparison(caller, request, {79, true}));
    EXPECT_EQ(bridge.responses, 1); EXPECT_TRUE(bridge.response.accept);
    EXPECT_EQ(bridge.response_request, request); EXPECT_EQ(bridge.response_generation.value, 1U);
    EXPECT_FALSE(control.respond_pairing_comparison(caller, request, {79, true}));
    EXPECT_EQ(bridge.responses, 1);
}
TEST_F(ComparisonControl, RogueCallerAndWrongRequestOrTokenCannotAnswer) {
    const auto request = enroll();
    EXPECT_FALSE(control.pairing_comparison(rogue, request));
    ASSERT_TRUE(control.pairing_comparison(caller, request));
    EXPECT_FALSE(control.respond_pairing_comparison(rogue, request, {79, true}));
    EXPECT_FALSE(control.respond_pairing_comparison(caller, core::PairingRequestId{request.value + 1}, {79, true}));
    EXPECT_FALSE(control.respond_pairing_comparison(caller, request, {80, true}));
    EXPECT_EQ(bridge.responses, 0);
}
TEST_F(ComparisonControl, HumanRejectionIsNotConvertedToAcceptance) {
    const auto request = enroll();
    ASSERT_TRUE(control.pairing_comparison(caller, request));
    EXPECT_TRUE(control.respond_pairing_comparison(caller, request, {79, false}));
    EXPECT_EQ(bridge.responses, 1); EXPECT_FALSE(bridge.response.accept);
}
TEST_F(ComparisonControl, PeerSwapBetweenPresentationAndResponseFailsClosed) {
    const auto request = enroll();
    ASSERT_TRUE(control.pairing_comparison(caller, request));
    bridge.challenge->peer.address = "02:00:00:00:00:02";
    EXPECT_FALSE(control.respond_pairing_comparison(caller, request, {79, true}));
    EXPECT_EQ(bridge.responses, 0); EXPECT_EQ(bridge.cancellations, 1);
}
TEST_F(ComparisonControl, WrongPeerCannotBePresented) {
    const auto request = enroll();
    bridge.challenge->peer.adapter = "02:00:00:00:00:BB";
    EXPECT_FALSE(control.pairing_comparison(caller, request));
    EXPECT_EQ(bridge.responses, 0); EXPECT_EQ(bridge.cancellations, 1);
}
TEST_F(ComparisonControl, ConsumerLossAndReregistrationCannotAnswerOldChallenge) {
    const auto request = enroll();
    ASSERT_TRUE(control.pairing_comparison(caller, request));
    credentials.remove_owner(name);
    EXPECT_FALSE(control.respond_pairing_comparison(caller, request, {79, true}));
    EXPECT_EQ(bridge.teardowns, 1);
    credentials.set_owner(name, caller);
    ASSERT_TRUE(control.register_consumer(caller, name));
    EXPECT_FALSE(control.pairing_comparison(caller, request));
    EXPECT_FALSE(control.respond_pairing_comparison(caller, request, {79, true}));
    EXPECT_EQ(bridge.responses, 0);
}
TEST_F(ComparisonControl, CancelledRequestCannotAnswerAndDiagnosticsContainNoNumber) {
    const auto request = enroll();
    ASSERT_TRUE(control.pairing_comparison(caller, request));
    ASSERT_TRUE(control.cancel_phone_pairing(caller, request));
    EXPECT_FALSE(control.respond_pairing_comparison(caller, request, {79, true}));
    EXPECT_EQ(bridge.responses, 0);
    for (const auto& event : events.events) {
        if (const auto* diagnostic = std::get_if<ipc::DiagnosticEmitted>(&event)) {
            EXPECT_NE(diagnostic->subject, 42U); EXPECT_NE(diagnostic->subject, 79U);
        }
    }
}
TEST_F(ComparisonControl, RejectionLeavesNoApprovalOrPending) {
    const auto request = enroll();
    ASSERT_TRUE(control.pairing_comparison(caller, request));
    ASSERT_TRUE(control.respond_pairing_comparison(caller, request, {79, false}));
    expect_empty();
    EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U);
}
TEST_F(ComparisonControl, CancellationLeavesNoApprovalOrPending) {
    const auto request = enroll();
    ASSERT_TRUE(control.cancel_phone_pairing(caller, request));
    expect_empty();
    EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U);
}
TEST_F(ComparisonControl, TimeoutLeavesNoApprovalOrPending) {
    ComparisonClock clock;
    enroll(); clock.now += std::chrono::seconds{61}; (void)control.state();
    expect_empty();
    EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U);
}
TEST_F(ComparisonControl, DisconnectLeavesNoApprovalOrPending) {
    enroll(); credentials.remove_owner(name); (void)control.state();
    expect_empty();
    EXPECT_EQ(bridge.teardowns, 1); EXPECT_EQ(count_closed(), 1U);
}
TEST_F(ComparisonControl, ReceiverRestartLeavesNoApprovalOrPending) {
    enroll(); control.shutdown();
    trust::ApprovedPhoneStore reopened{directory / "store"}; ASSERT_TRUE(reopened.load());
    EXPECT_TRUE(reopened.phones().empty()); expect_empty();
    EXPECT_EQ(bridge.teardowns, 1); EXPECT_EQ(count_closed(), 1U);
}
TEST_F(ComparisonControl, StoreReloadInvalidatesPendingEnrollment) {
    const auto request = enroll(); ASSERT_TRUE(store.load()); (void)control.state();
    expect_empty();
    EXPECT_FALSE(control.pairing_comparison(caller, request)); EXPECT_EQ(count_closed(), 1U);
}
TEST_F(ComparisonControl, HelperFailureAfterAcceptanceLeavesNoApprovalOrPending) {
    const auto request = enroll(); ASSERT_TRUE(control.pairing_comparison(caller, request));
    bridge.fail_after_response = true;
    (void)control.respond_pairing_comparison(caller, request, {79, true});
    (void)control.state();
    expect_empty();
    EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U);
}

TEST_F(ComparisonControl, AcceptanceWaitsForBondAcknowledgementBeforePersistence) {
    bridge.bonded = false;
    const auto request = enroll(); ASSERT_TRUE(control.pairing_comparison(caller, request));
    ASSERT_TRUE(control.respond_pairing_comparison(caller, request, {79, true}));
    EXPECT_TRUE(store.phones().empty()); EXPECT_EQ(phones.pending_count(), 1U);
    bridge.bonded = true; (void)control.state();
    trust::test::settle(control);
    ASSERT_EQ(store.phones().size(), 1U); EXPECT_EQ(phones.pending_count(), 0U);
    EXPECT_FALSE(bridge.approved_at_call);
    EXPECT_FALSE(bridge.approved_at_bond);
    trust::ApprovedPhoneStore reopened{directory / "store"}; ASSERT_TRUE(reopened.load());
    EXPECT_EQ(reopened.phones().size(), 1U);
}

TEST_F(ComparisonControl, StoreReloadBeforeComparisonOpensRetiresRequest) {
    const auto request = control.request_add_phone(caller); ASSERT_TRUE(request);
    ASSERT_TRUE(store.load()); (void)control.state();
    expect_empty(); EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U);
    EXPECT_FALSE(control.confirm_phone_pairing(caller, request.value()));
}
TEST_F(ComparisonControl, TimeoutBeforeComparisonOpensRetiresRequest) {
    ComparisonClock clock;
    const auto request = control.request_add_phone(caller); ASSERT_TRUE(request);
    clock.now += std::chrono::seconds{61}; (void)control.state();
    expect_empty(); EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U);
    EXPECT_FALSE(control.confirm_phone_pairing(caller, request.value()));
}
TEST_F(ComparisonControl, RequestDeadlinePassingDuringHelperConfirmRetiresActivatedAuthority) {
    // The comparison confirm path uses the policy's own deadline predicate before and after the
    // helper call; an expiry during the call must not open an enrolment on activated authority.
    ComparisonClock clock;
    const auto request = control.request_add_phone(caller); ASSERT_TRUE(request);
    bridge.on_confirm = [&] { clock.now += std::chrono::seconds{61}; };
    const auto confirmed = control.confirm_phone_pairing(caller, request.value());
    ASSERT_FALSE(confirmed);
    EXPECT_EQ(confirmed.error().code(), ErrorCode::session_pairing_timeout);
    EXPECT_EQ(bridge.confirmations, 1); EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U);
    EXPECT_FALSE(control.pairing_window_open());
    EXPECT_FALSE(control.pairing_comparison(caller, request.value()));
    EXPECT_EQ(phones.pending_count(), 0U); EXPECT_TRUE(store.phones().empty());
}
TEST_F(ComparisonControl, RequestDeadlineBeforeAcknowledgementRecordsNothingEvenWithinEnrolmentWindow) {
    // The request's deadline (60 s from the request) passes while the enrolment window (60 s from
    // the confirm) is still open: the shared predicate still stops the acknowledgement.
    ComparisonClock clock;
    const auto request = control.request_add_phone(caller); ASSERT_TRUE(request);
    clock.now += std::chrono::seconds{30};
    ASSERT_TRUE(control.confirm_phone_pairing(caller, request.value()));
    ASSERT_TRUE(control.pairing_comparison(caller, request.value()));
    bridge.on_bond_confirmed = [&] { clock.now += std::chrono::seconds{35}; };
    (void)control.respond_pairing_comparison(caller, request.value(), {79, true});
    EXPECT_EQ(bridge.acknowledgements, 0);
    EXPECT_EQ(bridge.forgets, 0); EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U); EXPECT_TRUE(store.phones().empty());
}

// P2a: the helper records the managed bond only when the receiver asks it to acknowledge, after
// every receiver-side check; a failure afterwards is retired through the tracked revocation.
class AcknowledgementOrder : public ComparisonControl {
protected:
    ComparisonClock clock;
    core::PairingRequestId request;
    void SetUp() override {
        ComparisonControl::SetUp();
        request = enroll();
        ASSERT_TRUE(control.pairing_comparison(caller, request));
    }
    void answer() { (void)control.respond_pairing_comparison(caller, request, {79, true}); }
    void accept() { answer(); trust::test::settle(control); }
    void expect_retired_once() {
        EXPECT_EQ(bridge.forgets, 1);
        ASSERT_EQ(bridge.snapshots.size(), 1U);
        EXPECT_FALSE(bridge.snapshots[0].phone);
        const auto peer = helper::revocation_peer(bridge.snapshots[0]);
        ASSERT_TRUE(peer); EXPECT_EQ(*peer, *bridge.prepared);
        ASSERT_EQ(bridge.retirement_batches.size(), 1U);
        ASSERT_EQ(bridge.retirement_batches[0].size(), 1U);
        EXPECT_EQ(bridge.retirement_batches[0][0].request, request);
        EXPECT_EQ(control.pending_revocations(), 0U);
        EXPECT_TRUE(store.phones().empty());
    }
};
TEST_F(AcknowledgementOrder, DeadlineBeforeAcknowledgementRecordsNothing) {
    bridge.on_bond_confirmed = [&] { clock.now += std::chrono::seconds{61}; };
    accept();
    EXPECT_EQ(bridge.acknowledgements, 0);
    EXPECT_EQ(bridge.forgets, 0); EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U); EXPECT_TRUE(store.phones().empty());
}
TEST_F(AcknowledgementOrder, ConsumerLossBeforeAcknowledgementRecordsNothing) {
    bridge.on_bond_confirmed = [&] { credentials.remove_owner(name); };
    accept();
    EXPECT_EQ(bridge.acknowledgements, 0);
    EXPECT_EQ(bridge.forgets, 0); EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_EQ(bridge.teardowns, 1); EXPECT_TRUE(store.phones().empty());
}
TEST_F(AcknowledgementOrder, StoreReloadBeforeAcknowledgementRecordsNothing) {
    bridge.on_bond_confirmed = [&] { ASSERT_TRUE(store.load()); };
    accept();
    EXPECT_EQ(bridge.acknowledgements, 0);
    EXPECT_EQ(bridge.forgets, 0); EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_EQ(bridge.cancellations, 1); EXPECT_EQ(count_closed(), 1U); EXPECT_TRUE(store.phones().empty());
}
TEST_F(AcknowledgementOrder, FailedAcknowledgementRetiresPossiblyRecordedBond) {
    bridge.acknowledgement = Error{ErrorCode::timeout};
    accept();
    EXPECT_EQ(bridge.acknowledgements, 1);
    expect_retired_once();
}
TEST_F(AcknowledgementOrder, AcknowledgementHappensBeforeAnyStoreWrite) {
    accept();
    EXPECT_EQ(bridge.acknowledgements, 1); EXPECT_FALSE(bridge.approved_at_acknowledgement);
    EXPECT_EQ(store.phones().size(), 1U); EXPECT_EQ(bridge.forgets, 0);
}
TEST_F(AcknowledgementOrder, DeadlineAfterAcknowledgementIsRetiredThroughRevocation) {
    bridge.on_acknowledge = [&] { clock.now += std::chrono::seconds{61}; };
    accept();
    EXPECT_EQ(bridge.acknowledgements, 1);
    expect_retired_once();
}
TEST_F(AcknowledgementOrder, ConsumerLossAfterAcknowledgementIsRetiredThroughRevocation) {
    bridge.on_acknowledge = [&] { credentials.remove_owner(name); };
    accept();
    EXPECT_EQ(bridge.acknowledgements, 1);
    expect_retired_once();
}
TEST_F(AcknowledgementOrder, StoreWriteFailureAfterAcknowledgementLeadsToTrackedRetirement) {
    // Given: the bond is acknowledged, then the trust-store write fails; the bond removal also fails.
    bridge.bond = Error{ErrorCode::helper_unavailable};
    {
        trust::test::faults::ScopedFault failing{trust::test::faults::Fault::temp_fsync};
        accept();
    }
    // Then: nothing is stored, and the failed removal stays tracked in the existing revocation record.
    EXPECT_EQ(bridge.acknowledgements, 1);
    EXPECT_TRUE(store.phones().empty()); EXPECT_EQ(phones.pending_count(), 0U);
    EXPECT_EQ(control.pending_revocations(), 1U);
    EXPECT_EQ(bridge.bond_attempts, 1);
    // And the identity cannot be enrolled again while its bond is still not retired.
    const auto blocked = control.request_add_phone(caller);
    ASSERT_FALSE(blocked); EXPECT_EQ(blocked.error().code(), ErrorCode::trust_rejected);
    // When: the removal succeeds on a later owner reconciliation (paced, not on every call).
    bridge.bond = {};
    (void)control.state();
    EXPECT_EQ(bridge.bond_attempts, 1) << "retry must be paced";
    clock.now += std::chrono::seconds{3};
    (void)control.state();
    // Then: the bond is retired, the record is cleared and the phone can enrol again.
    EXPECT_EQ(bridge.bond_attempts, 2);
    EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_TRUE(control.request_add_phone(caller));
}

// The helper admits the bond only through the second, explicit step after the durable store write.
TEST_F(AcknowledgementOrder, CommitFollowsTheDurableStoreWrite) {
    accept();
    EXPECT_EQ(bridge.acknowledgements, 1); EXPECT_EQ(bridge.commits, 1);
    EXPECT_TRUE(bridge.approved_at_commit) << "committed before the trust write";
    EXPECT_EQ(store.phones().size(), 1U); EXPECT_EQ(bridge.forgets, 0);
    EXPECT_FALSE(has_diagnostic("pairing_commit_failed"));
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "approved");
}
TEST_F(AcknowledgementOrder, FailedCommitRetractsTheApproval) {
    bridge.commitment = Error{ErrorCode::timeout};
    accept();
    EXPECT_EQ(bridge.commits, 1);
    EXPECT_TRUE(has_diagnostic("pairing_commit_failed"));
    EXPECT_TRUE(store.phones().empty()) << "an approval whose bond was not admitted stayed";
    trust::ApprovedPhoneStore reopened{directory / "store"}; ASSERT_TRUE(reopened.load());
    EXPECT_TRUE(reopened.phones().empty());
    ASSERT_EQ(bridge.snapshots.size(), 1U);
    EXPECT_TRUE(bridge.snapshots[0].phone) << "the retraction must revoke the approved phone";
    EXPECT_EQ(helper::revocation_peer(bridge.snapshots[0]), bridge.prepared);
    EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "retracted");
}
TEST_F(AcknowledgementOrder, NotDurableApprovalIsNeverCommittedAndIsRetracted) {
    {
        trust::test::faults::ScopedFault uncertain{trust::test::faults::Fault::dir_fsync};
        accept();
    }
    EXPECT_TRUE(has_diagnostic("pairing_approval_not_durable"));
    EXPECT_EQ(bridge.commits, 0) << "a write that is not durable was committed to the helper";
    EXPECT_TRUE(has_diagnostic("pairing_commit_failed"));
    EXPECT_TRUE(store.phones().empty());
    EXPECT_EQ(bridge.snapshots.size(), 1U);
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "not_durable");
}
TEST_F(AcknowledgementOrder, NotDurableApprovalDurablyRetractedReportsRetracted) {
    {
        trust::test::faults::ScopedFault first_only{trust::test::faults::Fault::dir_fsync_eio_once};
        accept();
    }
    EXPECT_TRUE(has_diagnostic("pairing_approval_not_durable"));
    EXPECT_EQ(bridge.commits, 0);
    EXPECT_TRUE(store.phones().empty());
    EXPECT_EQ(bridge.snapshots.size(), 1U);
    EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "retracted");
}
TEST_F(AcknowledgementOrder, DurableRetractionWithPendingHelperLegReportsRetracted) {
    bridge.commitment = Error{ErrorCode::timeout};
    bridge.bond = Error{ErrorCode::helper_unavailable};
    accept();
    EXPECT_EQ(bridge.commits, 1);
    EXPECT_TRUE(store.phones().empty());
    EXPECT_EQ(control.pending_revocations(), 1U);
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "retracted");
}
TEST_F(AcknowledgementOrder, FailedCommitWithNotDurableRetractionReportsNotDurable) {
    bridge.commitment = Error{ErrorCode::timeout};
    std::optional<trust::test::faults::ScopedFault> retract_sync_fault;
    bridge.on_commit = [&] {
        retract_sync_fault.emplace(trust::test::faults::Fault::dir_fsync);
    };
    accept();
    retract_sync_fault.reset();
    EXPECT_TRUE(store.phones().empty());
    EXPECT_EQ(bridge.snapshots.size(), 1U);
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "not_durable");
}
TEST_F(AcknowledgementOrder, FailedRetractionAfterCommitFailureReportsRetractionFailed) {
    bridge.commitment = Error{ErrorCode::timeout};
    std::optional<trust::test::faults::ScopedFault> retract_fault;
    bridge.on_commit = [&] {
        retract_fault.emplace(trust::test::faults::Fault::renameat);
    };
    accept();
    retract_fault.reset();
    EXPECT_EQ(store.phones().size(), 1U);
    EXPECT_EQ(bridge.cancellations, 1);
    EXPECT_EQ(count_closed(), 1U);
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "retraction_failed");
}
TEST_F(AcknowledgementOrder, FailedRetractionWithReconcilingBackendRetiresHelperSourceAndRetries) {
    bridge.reconciling = true;
    bridge.expect_empty_store = false;
    bridge.cancel_result = Error{ErrorCode::helper_unavailable};
    bridge.retirement_limit = 0;
    {
        trust::test::faults::ScopedFault first_sync{trust::test::faults::Fault::dir_fsync_eio_once};
        // Disk steps of the approval: temp sync, rename, directory sync (fails). From the
        // fourth on, the withdrawal's, every rename fails.
        trust::test::faults::set_observer([steps = 0]() mutable {
            if (++steps == 4) trust::test::faults::arm(trust::test::faults::Fault::renameat);
        });
        accept();
        trust::test::faults::set_observer({});
    }
    // The record stays in the file, but this run no longer trusts or offers it. The receiver
    // window closes with outcome "retraction_failed", and the failed source cancel stays
    // tracked for retry.
    EXPECT_TRUE(store.phones().empty());
    EXPECT_EQ(bridge.cancellations, 1);
    EXPECT_EQ(count_closed(), 1U);
    EXPECT_EQ(bridge.forgets, 0);
    EXPECT_EQ(control.pending_revocations(), 1U);
    EXPECT_TRUE(has_diagnostic("phone_revocation_retirement_pending"));

    // Querying the outcome runs owner refresh, which reconciles without the phone and makes
    // the first tracked source-retirement retry.
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "retraction_failed");
    ASSERT_FALSE(bridge.reconciled_sets.empty());
    EXPECT_TRUE(bridge.reconciled_sets.back().empty());
    EXPECT_EQ(bridge.forgets, 1);
    ASSERT_EQ(bridge.retirement_batches.size(), 1U);
    ASSERT_EQ(bridge.retirement_batches.back().size(), 1U);
    EXPECT_EQ(bridge.retirement_batches.back()[0].request, request);
    EXPECT_EQ(control.pending_revocations(), 1U);

    // Once the helper accepts the source retirement, the tracked record clears.
    bridge.retirement_limit.reset();
    clock.now += std::chrono::seconds{2};
    (void)control.state();
    EXPECT_EQ(bridge.forgets, 2);
    EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_TRUE(bridge.reconciled_sets.back().empty());
}

TEST_F(AcknowledgementOrder, RejectedComparisonReportsRejectedOutcome) {
    ASSERT_TRUE(control.respond_pairing_comparison(caller, request, {79, false}));
    EXPECT_TRUE(store.phones().empty());
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "rejected");
}

// With a reconciling helper (the production BusClient) the trust store is the single authority.
// A failed commit after a durable write keeps the approval: the enrolment's source is retired
// (closing the helper's window, which parks the bond) and the next reconciliation admits it.
TEST_F(AcknowledgementOrder, FailedCommitKeepsTheDurableApprovalForReconciliation) {
    bridge.reconciling = true;
    bridge.commitment = Error{ErrorCode::timeout};
    accept();
    EXPECT_EQ(bridge.commits, 1);
    EXPECT_TRUE(has_diagnostic("pairing_commit_failed"));
    EXPECT_EQ(store.phones().size(), 1U) << "a durable approval was withdrawn";
    trust::ApprovedPhoneStore reopened{directory / "store"}; ASSERT_TRUE(reopened.load());
    EXPECT_EQ(reopened.phones().size(), 1U);
    EXPECT_EQ(bridge.forgets, 0) << "the approval was retracted";
    EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_GE(bridge.cancellations, 1) << "the enrolment's source was not retired";
    EXPECT_EQ(count_closed(), 1U);
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "approved_commit_failed");
    (void)control.state();
    ASSERT_FALSE(bridge.reconciled_sets.empty()) << "no reconciliation after the failed commit";
    EXPECT_EQ(bridge.reconciled_sets.back(), std::vector<helper::PeerIdentity>{*bridge.prepared});
    EXPECT_TRUE(bridge.reconcile_forced.back());
}
// A trust write that fails after the acknowledgement leaves no receiver-side bond record: the
// store does not approve the bond, and the reconciliation it requests makes the helper remove it.
TEST_F(AcknowledgementOrder, StoreWriteFailureAfterAcknowledgementIsLeftToReconciliation) {
    bridge.reconciling = true;
    bridge.bond = Error{ErrorCode::helper_unavailable};
    {
        trust::test::faults::ScopedFault failing{trust::test::faults::Fault::temp_fsync};
        accept();
    }
    EXPECT_TRUE(store.phones().empty());
    EXPECT_EQ(control.pending_revocations(), 0U);
    EXPECT_EQ(bridge.bond_attempts, 0);
    (void)control.state();
    ASSERT_FALSE(bridge.reconciled_sets.empty());
    EXPECT_TRUE(bridge.reconciled_sets.back().empty());
    EXPECT_TRUE(control.request_add_phone(caller)) << "the receiver blocked a re-enrolment the helper journal decides";
}
// #90: the disk stalls during the trust write. The helper hears nothing until the write has
// ended: no commit, and no approved set that leaves the phone out (it would demote the bond).
class SlowApproval : public AcknowledgementOrder {
protected:
    void SetUp() override { AcknowledgementOrder::SetUp(); bridge.reconciling = true; }
    // Serves other calls until the write has ended.
    void settle() {
        for (int turn = 0; control.approval_pending() && turn < 1000; ++turn) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
            (void)control.state();
        }
        EXPECT_FALSE(control.approval_pending());
    }
};
TEST_F(SlowApproval, CommitsAndReportsOnlyAfterTheWriteHasEnded) {
    trust::test::faults::ScopedStall disk;
    answer();
    ASSERT_TRUE(control.approval_pending());
    bridge.reconciled_sets.clear();
    clock.now += std::chrono::seconds{30};
    (void)control.state();
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "pending");
    EXPECT_EQ(bridge.commits, 0);
    EXPECT_TRUE(bridge.reconciled_sets.empty());
    EXPECT_TRUE(store.phones().empty());
    disk.release();
    settle();
    EXPECT_EQ(bridge.commits, 1);
    EXPECT_TRUE(bridge.approved_at_commit);
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "approved");
    EXPECT_EQ(store.phones().size(), 1U);
}
TEST_F(SlowApproval, FailedWriteApprovesNothingAndIsLeftToReconciliation) {
    trust::test::faults::ScopedFault failing{trust::test::faults::Fault::temp_fsync};
    trust::test::faults::ScopedStall disk;
    answer();
    ASSERT_TRUE(control.approval_pending());
    disk.release();
    settle();
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "failed");
    EXPECT_EQ(bridge.commits, 0);
    EXPECT_TRUE(store.phones().empty());
    (void)control.state();
    ASSERT_FALSE(bridge.reconciled_sets.empty());
    EXPECT_TRUE(bridge.reconciled_sets.back().empty());
}
TEST_F(SlowApproval, NotDurableWriteIsRetractedAsBefore) {
    trust::test::faults::ScopedFault uncertain{trust::test::faults::Fault::dir_fsync};
    trust::test::faults::ScopedStall disk;
    answer();
    ASSERT_TRUE(control.approval_pending());
    disk.release();
    settle();
    EXPECT_EQ(bridge.commits, 0);
    EXPECT_TRUE(store.phones().empty());
    EXPECT_EQ(control.pairing_outcome(caller, request).value(), "not_durable");
}
TEST_F(SlowApproval, ConsumerLostDuringTheWriteLeavesTheBondToReconciliation) {
    trust::test::faults::ScopedStall disk;
    answer();
    ASSERT_TRUE(control.approval_pending());
    ASSERT_TRUE(control.unregister_consumer(caller));
    ASSERT_TRUE(control.register_consumer(caller, name));
    disk.release();
    settle();
    EXPECT_EQ(bridge.commits, 0) << "a commit for a consumer that has left";
    EXPECT_FALSE(control.pairing_window_open());
    EXPECT_EQ(store.phones().size(), 1U);
    EXPECT_EQ(control.recorded_pairing_outcome(request).value_or(""), "approved_commit_failed");
    (void)control.state();
    ASSERT_FALSE(bridge.reconciled_sets.empty());
    EXPECT_EQ(bridge.reconciled_sets.back(), std::vector<helper::PeerIdentity>{*bridge.prepared});
}
// The same, but the write ends "not durable". It is withdrawn although nobody is
// left to hear about it, and the helper is never offered the phone.
TEST_F(SlowApproval, NotDurableWriteIsWithdrawnAfterTheConsumerHasLeft) {
    trust::test::faults::ScopedFault uncertain{trust::test::faults::Fault::dir_fsync_eio_once};
    trust::test::faults::ScopedStall disk;
    answer();
    ASSERT_TRUE(control.approval_pending());
    bridge.reconciled_sets.clear();
    ASSERT_TRUE(control.unregister_consumer(caller));
    disk.release();
    settle();
    EXPECT_EQ(control.recorded_pairing_outcome(request).value_or(""), "retracted");
    EXPECT_TRUE(store.phones().empty());
    trust::ApprovedPhoneStore reopened{directory / "store"}; ASSERT_TRUE(reopened.load());
    EXPECT_TRUE(reopened.phones().empty());
    EXPECT_EQ(bridge.commits, 0);
    (void)control.state();
    ASSERT_FALSE(bridge.reconciled_sets.empty());
    for (const auto& offered : bridge.reconciled_sets) EXPECT_TRUE(offered.empty());
}
// Finding 3: revocation records whose bond leg the helper keeps refusing (it has no authority left,
// e.g. its managed state was lost) used to pin all 256 slots and block pairing and revocation. A
// reconciliation that succeeds with the identity absent from the store resolves the bond leg.
TEST_F(ComparisonControl, StuckBondRecordsAreResolvedByReconciliationAndNeverBlockPairing) {
    bridge.expect_empty_store = false;
    bridge.bond = Error{ErrorCode::helper_rejected};
    bridge.reconciling = true;
    for (int i = 0; i < 256; ++i) {
        char address[18];
        std::snprintf(address, sizeof address, "02:00:00:01:%02X:%02X", i / 256, i % 256);
        const auto phone = store.approve(trust::WirelessIdentity{address, "02:00:00:00:00:AA"});
        ASSERT_TRUE(phone);
        const auto forgotten = control.forget_phone(caller, phone.value());
        ASSERT_TRUE(forgotten || forgotten.error().code() != ErrorCode::ipc_queue_full) << "revocation blocked at " << i;
    }
    EXPECT_GE(bridge.bond_attempts, 256);
    (void)control.state();
    EXPECT_EQ(control.pending_revocations(), 0U) << "a resolved bond record pinned capacity";
    const auto request = control.request_add_phone(caller);
    EXPECT_TRUE(request) << "stuck records blocked pairing";
}

// Acknowledged-then-failed enrolments leave bond-leg records. They share the bounded retry loop of
// source-only records: a stalled helper cannot block a control call, and everything retires once
// the helper recovers.
// The injected clock is the only clock the enrolment reads, so the outcome cannot depend on how
// the host's steady clock compares with it (it used to: the enrolment deadline came from the real
// clock and was swept against the injected one, so a host up for less than ~940 s failed).
class StalledHelperRetirements : public ComparisonControl, public ::testing::WithParamInterface<bool> {};
TEST_P(StalledHelperRetirements, AreBoundedPerCallAndAllRetireOnRecovery) {
    using namespace std::chrono_literals;
    constexpr int kRecords = 40;
    // false: far behind the host clock; true: an hour ahead of it (a freshly booted host).
    auto fake_now = GetParam() ? real_steady_now() + std::chrono::hours{1} :
                                 std::chrono::steady_clock::time_point{std::chrono::seconds{1000}};
    ipc::ControlService budgeted{{1000}, {credentials, events, ids, phones, &bridge, [&] { return fake_now; }}};
    ASSERT_TRUE(budgeted.register_consumer(caller, name));
    bridge.bond = Error{ErrorCode::helper_unavailable};
    bridge.acknowledgement = Error{ErrorCode::timeout};
    for (int i = 0; i < kRecords; ++i) {
        char address[18]; std::snprintf(address, sizeof address, "02:00:00:00:10:%02X", i);
        bridge.prepared = helper::PeerIdentity{address, "02:00:00:00:00:AA"};
        bridge.challenge = helper::PairingComparison{79, 42, *bridge.prepared};
        const auto request = budgeted.request_add_phone(caller); ASSERT_TRUE(request);
        ASSERT_TRUE(budgeted.confirm_phone_pairing(caller, request.value()));
        ASSERT_TRUE(budgeted.pairing_comparison(caller, request.value()));
        (void)budgeted.respond_pairing_comparison(caller, request.value(), {79, true});
    }
    ASSERT_EQ(budgeted.pending_revocations(), static_cast<std::size_t>(kRecords));
    // A stalled helper: every attempt burns one second, so one control call makes one attempt.
    fake_now += 60s;
    bridge.on_forget = [&] { fake_now += 1s; };
    int before = bridge.forgets;
    (void)budgeted.state();
    EXPECT_EQ(bridge.forgets - before, 1) << "the time budget must stop the pass after the first stalled attempt";
    // A fast-failing helper: the attempt budget bounds a pass.
    bridge.on_forget = nullptr;
    fake_now += 60s;
    before = bridge.forgets;
    (void)budgeted.state();
    EXPECT_EQ(bridge.forgets - before, static_cast<int>(ipc::ControlService::kSourceRetirementAttemptBudget));
    // Recovery: every record retires; each pass stays within the budget.
    bridge.bond = {};
    int rounds = 0;
    while (budgeted.pending_revocations() != 0 && rounds++ < 3 * kRecords) {
        fake_now += 60s;
        before = bridge.forgets;
        (void)budgeted.state();
        EXPECT_LE(bridge.forgets - before, static_cast<int>(ipc::ControlService::kSourceRetirementAttemptBudget));
    }
    EXPECT_EQ(budgeted.pending_revocations(), 0U);
    EXPECT_LE(rounds, kRecords / 4 + 3) << "the round-robin cursor must reach every record";
}
INSTANTIATE_TEST_SUITE_P(ClockOrdering, StalledHelperRetirements, ::testing::Bool(),
    [](const auto& info) { return info.param ? std::string{"InjectedClockAheadOfHost"} : std::string{"InjectedClockBehindHost"}; });

}
