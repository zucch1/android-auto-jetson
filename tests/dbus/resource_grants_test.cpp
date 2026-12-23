// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/ControlBusClient.hpp>
#include <aa/ipc/ControlBusService.hpp>
#include <aa/ipc/ControlService.hpp>
#include <aa/ipc/ResourceGrants.hpp>

#include "fakes.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <poll.h>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using Clock = aa::ipc::ResourceGrantCore::Clock;
using aa::ErrorCode;
using aa::core::ConsumerId;
using aa::ipc::BusName;
using aa::ipc::ControlBusClient;
using aa::ipc::ControlBusService;
using aa::ipc::ControlEvent;
using aa::ipc::ControlEventSink;
using aa::ipc::ControlService;
using aa::ipc::ControlServiceConfig;
using aa::ipc::ControlServiceDeps;
using aa::ipc::GrantFence;
using aa::ipc::OperationFence;
using aa::ipc::PairingIdSource;
using aa::ipc::PeerCredentialLookup;
using aa::ipc::PhoneDirectory;
using aa::ipc::ResourceChangedEvent;
using aa::ipc::ResourceGrantCore;
using aa::ipc::ResourceKind;
using aa::ipc::ResourceMode;
using aa::ipc::ResourceModePolicy;
using aa::ipc::ResourceProofHooks;
using aa::ipc::ResourceState;
using aa::ipc::RetireOutcome;

class StubProofHooks final : public ResourceProofHooks {
public:
    RetireOutcome next_outcome{RetireOutcome::pending};
    std::vector<std::pair<OperationFence, std::string>> retired{};
    std::vector<OperationFence> late_effects{};

    RetireOutcome begin_retire(const OperationFence& fence, std::string_view reason) override {
        retired.emplace_back(fence, std::string{reason});
        return next_outcome;
    }

    void retire_late_effect(const OperationFence& fence) override {
        late_effects.push_back(fence);
    }
};

class StubCredentials final : public PeerCredentialLookup {
public:
    std::map<std::string, std::uint32_t> uids{};
    std::map<std::string, std::string> owners{};

    aa::core::Result<std::uint32_t> unix_uid(const BusName& connection) const override {
        if (const auto it = uids.find(connection.value); it != uids.end()) return it->second;
        return aa::Error{ErrorCode::ipc_peer_unauthorized};
    }

    aa::core::Result<BusName> name_owner(const BusName& name) const override {
        if (const auto it = owners.find(name.value); it != owners.end()) return BusName{it->second};
        return aa::Error{ErrorCode::ipc_peer_unauthorized};
    }
};

class RecordingEvents final : public ControlEventSink {
public:
    std::vector<ControlEvent> events{};
    void emit(const ControlEvent& event) override { events.push_back(event); }
};

class SeqPairingIds final : public PairingIdSource {
public:
    aa::core::PairingRequestId next() override { return aa::core::PairingRequestId{id_++}; }
private:
    std::uint64_t id_{1};
};

class EmptyPhones : public PhoneDirectory {
public:
    aa::core::Result<void> forget(aa::core::PhoneId) override { return aa::Error{ErrorCode::invalid_argument}; }
    aa::core::Result<void> pairing_requested(aa::core::PairingRequestId) override {
        return aa::Error{ErrorCode::invalid_argument};
    }
    aa::core::Result<aa::core::PhoneId> pairing_confirmed(aa::core::PairingRequestId) override {
        return aa::Error{ErrorCode::invalid_argument};
    }
    void pairing_cancelled(aa::core::PairingRequestId) override {}
    std::vector<aa::core::PairingRequestId> reap_expired() override { return {}; }
    std::vector<aa::core::PairingRequestId> take_invalidated_pairings() override { return {}; }
};

void clear_all_baselines(ResourceGrantCore& core) {
    for (const auto kind : aa::ipc::kAllResources) {
        const auto fence = core.pending_retire_fence(kind);
        ASSERT_TRUE(fence.has_value());
        ASSERT_TRUE(core.report_baseline_clean(*fence).has_value());
    }
}

TEST(ResourceGrants, StartupBeginsWithBarrierAndUnprovenBaseline) {
    std::vector<ResourceChangedEvent> changes;
    ResourceGrantCore core(42, nullptr, [&](const ResourceChangedEvent& e) { changes.push_back(e); });
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    EXPECT_EQ(core.incarnation(), 42ULL);
    EXPECT_TRUE(core.barrier_raised());
    EXPECT_EQ(core.barrier_generation(), 1ULL);

    const auto res = core.get_resources(ConsumerId{1}, t0);
    EXPECT_EQ(res.at("incarnation"), "42");
    EXPECT_EQ(res.at("registration"), "1");
    EXPECT_EQ(res.at("barrier"), "1");
    EXPECT_EQ(res.at("barrier.outcome"), "unproven");
    EXPECT_EQ(res.at("wifi.state"), "unproven");
    EXPECT_EQ(res.at("bluetooth.state"), "unproven");
    EXPECT_EQ(res.at("audio.state"), "unproven");
    EXPECT_EQ(res.at("screen.state"), "unproven");

    // Cannot grant while barrier is raised.
    auto blocked = core.grant_resource(ConsumerId{1}, 42, "wifi", 0, 0, {}, t0);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(blocked.error().code(), ErrorCode::ipc_stale_state);

    // Lowering barrier still blocks grant while baseline is unproven (G3).
    ASSERT_TRUE(core.resume_grants(42, 1, t0).has_value());
    EXPECT_FALSE(core.barrier_raised());
    blocked = core.grant_resource(ConsumerId{1}, 42, "wifi", 0, 0, {}, t0);
    ASSERT_FALSE(blocked.has_value());
    EXPECT_EQ(blocked.error().code(), ErrorCode::ipc_stale_state);

    // Quarantine stays unproven with reason quarantine and advances the baseline fence.
    const auto startup_fence = core.pending_retire_fence(ResourceKind::wifi);
    ASSERT_TRUE(startup_fence.has_value());
    const auto quarantine_fence = core.report_baseline_quarantine(ResourceKind::wifi);
    ASSERT_TRUE(quarantine_fence.has_value());
    EXPECT_NE(quarantine_fence.value().operation, startup_fence->operation);
    EXPECT_EQ(core.get_resources(ConsumerId{1}, t0).at("wifi.reason"), "quarantine");

    // Clean baseline with the current fence moves resource to idle and permits granting.
    ASSERT_TRUE(core.report_baseline_clean(quarantine_fence.value()).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::idle);
    const auto granted = core.grant_resource(ConsumerId{1}, 42, "wifi", 0, 0, {}, t0);
    ASSERT_TRUE(granted.has_value());
    EXPECT_EQ(granted.value(), 1ULL);
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::granted);
}

TEST(ResourceGrants, FullLifecycleAndLateCompletionFence) {
    StubProofHooks hooks;
    std::vector<ResourceChangedEvent> changes;
    ResourceGrantCore core(77, &hooks, [&](const ResourceChangedEvent& e) { changes.push_back(e); });
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(77, 1, t0).has_value());

    // idle -> wanted -> refused -> wanted -> granted -> acquiring -> active -> end_use -> granted
    const auto want1 = core.request_resource(ResourceKind::audio, ConsumerId{1}, t0);
    ASSERT_TRUE(want1.has_value());
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::wanted);

    // Invalid refusal reason rejected.
    auto bad_refuse = core.refuse_resource(ConsumerId{1}, 77, "audio", want1.value(), "bogus", t0);
    ASSERT_FALSE(bad_refuse.has_value());
    EXPECT_EQ(bad_refuse.error().code(), ErrorCode::ipc_malformed_request);

    ASSERT_TRUE(core.refuse_resource(ConsumerId{1}, 77, "audio", want1.value(), "busy", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::refused);

    // Second refuse on spent want_id fails StaleState.
    auto dup_refuse = core.refuse_resource(ConsumerId{1}, 77, "audio", want1.value(), "busy", t0);
    ASSERT_FALSE(dup_refuse.has_value());
    EXPECT_EQ(dup_refuse.error().code(), ErrorCode::ipc_stale_state);

    const auto want2 = core.request_resource(ResourceKind::audio, ConsumerId{1}, t0);
    ASSERT_TRUE(want2.has_value());
    EXPECT_GT(want2.value(), want1.value());

    // Wrong want_id fails StaleState.
    auto bad_grant = core.grant_resource(ConsumerId{1}, 77, "audio", want1.value(), 0, {}, t0);
    ASSERT_FALSE(bad_grant.has_value());
    EXPECT_EQ(bad_grant.error().code(), ErrorCode::ipc_stale_state);

    const auto grant1 = core.grant_resource(ConsumerId{1}, 77, "audio", want2.value(), 0, {}, t0);
    ASSERT_TRUE(grant1.has_value());
    EXPECT_EQ(grant1.value(), 1ULL);

    const auto op1 = core.begin_acquire(ResourceKind::audio, t0);
    ASSERT_TRUE(op1.has_value());
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::acquiring);
    EXPECT_TRUE(core.confirm_acquired(op1.value(), t0));
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::active);

    // Session end returning active -> granted waits for cleanup proof before next acquiring (§2.2).
    hooks.next_outcome = RetireOutcome::pending;
    const auto retire1 = core.end_use(op1.value(), t0);
    ASSERT_TRUE(retire1.has_value());
    EXPECT_FALSE(core.begin_acquire(ResourceKind::audio, t0).has_value());

    ASSERT_TRUE(core.report_proof(retire1.value(), true, "session_ended", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::granted);

    // Start second acquire, revoke mid-acquire, then deliver late completion (G2).
    const auto op2 = core.begin_acquire(ResourceKind::audio, t0);
    ASSERT_TRUE(op2.has_value());
    const auto rev = core.revoke_resource(ConsumerId{1}, 77, "audio", grant1.value(), 2000, "user", t0);
    ASSERT_TRUE(rev.has_value());
    EXPECT_EQ(rev.value().at("state"), "revoking");

    EXPECT_FALSE(core.confirm_acquired(op2.value(), t0));
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::revoking);
    ASSERT_EQ(hooks.late_effects.size(), 1U);
    EXPECT_EQ(hooks.late_effects.front(), op2.value());
}

TEST(ResourceGrants, StaleForeignDuplicateAndHistory64) {
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::released;
    ResourceGrantCore core(99, &hooks);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(99, 1, t0).has_value());

    // Wrong incarnation -> StaleIncarnation (G1, G8).
    auto stale_inc = core.grant_resource(ConsumerId{1}, 98, "wifi", 0, 0, {}, t0);
    ASSERT_FALSE(stale_inc.has_value());
    EXPECT_EQ(stale_inc.error().code(), ErrorCode::ipc_stale_incarnation);
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::idle);

    // Unknown resource / zero grant -> MalformedRequest (G8).
    EXPECT_EQ(core.grant_resource(ConsumerId{1}, 99, "gps", 0, 0, {}, t0).error().code(),
              ErrorCode::ipc_malformed_request);
    EXPECT_EQ(core.get_grant(ConsumerId{1}, 99, "wifi", 0, t0).error().code(),
              ErrorCode::ipc_malformed_request);
    EXPECT_EQ(core.get_grant(ConsumerId{1}, 99, "wifi", 999, t0).error().code(),
              ErrorCode::ipc_malformed_request);

    // Grant under registration 1, then query/revoke from foreign registration 2 -> PeerUnauthorized (G8).
    const auto g1 = core.grant_resource(ConsumerId{1}, 99, "wifi", 0, 0, {}, t0);
    ASSERT_TRUE(g1.has_value());
    EXPECT_EQ(core.get_grant(ConsumerId{2}, 99, "wifi", g1.value(), t0).error().code(),
              ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(core.revoke_resource(ConsumerId{2}, 99, "wifi", g1.value(), 1000, "user", t0).error().code(),
              ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(core.grant_resource(ConsumerId{2}, 99, "wifi", 0, g1.value(), {}, t0).error().code(),
              ErrorCode::ipc_peer_unauthorized);

    // Exact duplicate grant fails StaleState.
    EXPECT_EQ(core.grant_resource(ConsumerId{1}, 99, "wifi", 0, 0, {}, t0).error().code(),
              ErrorCode::ipc_stale_state);

    // Revoke synchronously -> released; repeated identical revoke returns released (G5).
    const auto r1 = core.revoke_resource(ConsumerId{1}, 99, "wifi", g1.value(), 1000, "user", t0);
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1.value().at("state"), "released");
    const auto r2 = core.revoke_resource(ConsumerId{1}, 99, "wifi", g1.value(), 5000, "user",
                                         t0 + std::chrono::milliseconds{500});
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(r2.value().at("state"), "released");
    EXPECT_EQ(r2.value().at("deadline_ms_left"), "0");

    // Last 64 retired grants per registration remain queryable (G8).
    for (int i = 0; i < 70; ++i) {
        const auto g = core.grant_resource(ConsumerId{1}, 99, "wifi", 0, 0, {}, t0);
        ASSERT_TRUE(g.has_value());
        ASSERT_TRUE(core.revoke_resource(ConsumerId{1}, 99, "wifi", g.value(), 1000, "user", t0).has_value());
    }
    // Total 71 retired grants (1..71): grant 1..7 evicted, 8..71 retained.
    EXPECT_EQ(core.get_grant(ConsumerId{1}, 99, "wifi", 1, t0).error().code(),
              ErrorCode::ipc_malformed_request);
    const auto kept = core.get_grant(ConsumerId{1}, 99, "wifi", 71, t0);
    ASSERT_TRUE(kept.has_value());
    EXPECT_EQ(kept.value().at("state"), "released");
    EXPECT_EQ(kept.value().at("reason"), "revoked");
}

TEST(ResourceGrants, DeadlineShorteningAndMonotonicExpiry) {
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::pending;
    ResourceGrantCore core(101, &hooks);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(101, 1, t0).has_value());

    const auto g1 = core.grant_resource(ConsumerId{1}, 101, "wifi", 0, 0, {}, t0);
    ASSERT_TRUE(g1.has_value());
    ASSERT_TRUE(core.begin_acquire(ResourceKind::wifi, t0).has_value());

    // First revoke fixes monotonic deadline at t0 + 5000ms.
    const auto ack = core.revoke_resource(ConsumerId{1}, 101, "wifi", g1.value(), 5000, "user", t0);
    ASSERT_TRUE(ack.has_value());
    EXPECT_EQ(ack.value().at("state"), "revoking");
    EXPECT_EQ(ack.value().at("deadline_ms_left"), "5000");

    // Duplicate retry at t0 + 2000ms with wire duration 5000ms MUST NOT extend (remains 3000ms).
    const auto t1 = t0 + std::chrono::milliseconds{2000};
    const auto retry = core.revoke_resource(ConsumerId{1}, 101, "wifi", g1.value(), 5000, "user", t1);
    ASSERT_TRUE(retry.has_value());
    EXPECT_EQ(retry.value().at("state"), "revoking");
    EXPECT_EQ(retry.value().at("deadline_ms_left"), "3000");

    // Shorter wire duration (1000ms at t0 + 2500ms -> t0 + 3500ms) DOES shorten deadline.
    const auto t2 = t0 + std::chrono::milliseconds{2500};
    const auto shortened = core.revoke_resource(ConsumerId{1}, 101, "wifi", g1.value(), 1000, "sleep", t2);
    ASSERT_TRUE(shortened.has_value());
    EXPECT_EQ(shortened.value().at("state"), "revoking");
    EXPECT_EQ(shortened.value().at("deadline_ms_left"), "1000");

    // Past t0 + 3500ms -> unproven(deadline_missed).
    const auto t3 = t0 + std::chrono::milliseconds{3500};
    const auto after = core.get_grant(ConsumerId{1}, 101, "wifi", g1.value(), t3);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after.value().at("state"), "unproven");
    EXPECT_EQ(after.value().at("reason"), "deadline_missed");
    EXPECT_EQ(after.value().at("deadline_ms_left"), "0");

    // No new grant while unproven (G3).
    EXPECT_EQ(core.grant_resource(ConsumerId{1}, 101, "wifi", 0, 0, {}, t3).error().code(),
              ErrorCode::ipc_stale_state);

    // Late proof resolves unproven -> released -> idle.
    const auto retire_fence = core.pending_retire_fence(ResourceKind::wifi);
    ASSERT_TRUE(retire_fence.has_value());
    ASSERT_TRUE(core.report_proof(*retire_fence, true, "revoked", t3).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::idle);
    const auto resolved = core.get_grant(ConsumerId{1}, 101, "wifi", g1.value(), t3);
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(resolved.value().at("state"), "released");
}

TEST(ResourceGrants, BarrierReleaseAllAndResume) {
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::pending;
    ResourceGrantCore core(202, &hooks);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(202, 1, t0).has_value());
    // Idempotent resume on lowered current generation (G6).
    ASSERT_TRUE(core.resume_grants(202, 1, t0).has_value());
    // Wrong generation fails StaleState.
    EXPECT_EQ(core.resume_grants(202, 0, t0).error().code(), ErrorCode::ipc_stale_state);
    EXPECT_EQ(core.resume_grants(202, 2, t0).error().code(), ErrorCode::ipc_stale_state);

    const auto gw = core.grant_resource(ConsumerId{1}, 202, "wifi", 0, 0, {}, t0);
    const auto ga = core.grant_resource(ConsumerId{1}, 202, "audio", 0, 0, {}, t0);
    ASSERT_TRUE(gw.has_value());
    ASSERT_TRUE(ga.has_value());
    ASSERT_TRUE(core.begin_acquire(ResourceKind::wifi, t0).has_value());
    ASSERT_TRUE(core.begin_acquire(ResourceKind::audio, t0).has_value());

    // ReleaseAll raises generation 2 and reports revoking list (acknowledgment != completion).
    const auto rel1 = core.release_all(ConsumerId{1}, 202, 4000, "sleep", t0);
    ASSERT_TRUE(rel1.has_value());
    EXPECT_EQ(rel1.value().at("barrier"), "2");
    EXPECT_EQ(rel1.value().at("outcome"), "revoking");
    EXPECT_EQ(rel1.value().at("revoking"), "wifi,audio");
    EXPECT_EQ(rel1.value().at("unproven"), "");
    EXPECT_EQ(rel1.value().at("deadline_ms_left"), "4000");

    // Repeated ReleaseAll under raised barrier returns SAME generation 2 and shortens deadline.
    const auto t1 = t0 + std::chrono::milliseconds{1000};
    const auto rel2 = core.release_all(ConsumerId{1}, 202, 1500, "sleep", t1);
    ASSERT_TRUE(rel2.has_value());
    EXPECT_EQ(rel2.value().at("barrier"), "2");
    EXPECT_EQ(rel2.value().at("deadline_ms_left"), "1500");

    // Proof arrives for wifi, then audio -> aggregate becomes released.
    const auto wifi_retire = core.pending_retire_fence(ResourceKind::wifi);
    const auto audio_retire = core.pending_retire_fence(ResourceKind::audio);
    ASSERT_TRUE(wifi_retire.has_value());
    ASSERT_TRUE(audio_retire.has_value());
    ASSERT_TRUE(core.report_proof(*wifi_retire, true, "revoked", t1).has_value());
    EXPECT_EQ(core.get_resources(ConsumerId{1}, t1).at("barrier.revoking"), "audio");
    ASSERT_TRUE(core.report_proof(*audio_retire, true, "revoked", t1).has_value());
    const auto rel3 = core.release_all(ConsumerId{1}, 202, 1500, "sleep", t1);
    ASSERT_TRUE(rel3.has_value());
    EXPECT_EQ(rel3.value().at("barrier"), "2");
    EXPECT_EQ(rel3.value().at("outcome"), "released");
    EXPECT_EQ(rel3.value().at("revoking"), "");

    // Old barrier generation fails StaleState; exact generation lowers barrier.
    EXPECT_EQ(core.resume_grants(202, 1, t1).error().code(), ErrorCode::ipc_stale_state);
    ASSERT_TRUE(core.resume_grants(202, 2, t1).has_value());
    EXPECT_FALSE(core.barrier_raised());
}

TEST(ResourceGrants, StaleAndDuplicateResumeDoNotPollExpiredRetirements) {
    const auto now = Clock::now();
    const ConsumerId owner{1};
    ResourceGrantCore core(202);
    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(202, 1, now));
    ASSERT_TRUE(core.grant_resource(owner, 202, "audio", 0, 0, {}, now));
    ASSERT_TRUE(core.begin_acquire(ResourceKind::audio, now));
    ASSERT_TRUE(core.release_all(owner, 202, 100, "sleep", now));
    ASSERT_TRUE(core.resume_grants(202, 2, now));

    const auto late = now + std::chrono::milliseconds{101};
    EXPECT_EQ(core.resume_grants(202, 1, late).error().code(), ErrorCode::ipc_stale_state);
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::revoking);
    ASSERT_TRUE(core.resume_grants(202, 2, late));
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::revoking);
    core.poll_deadlines(late);
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::unproven);
}

TEST(ResourceGrants, SleepWaitsForBothScreenOwnersEvenAfterDeadline) {
    const auto now = Clock::now();
    const ConsumerId owner{1};
    ResourceGrantCore core(202);
    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(202, 1, now));
    const auto grant = core.grant_resource(owner, 202, "screen", 0, 0, {}, now);
    ASSERT_TRUE(grant);
    const auto attachment = core.attach_screen(now);
    ASSERT_TRUE(core.try_activate_screen(owner, now));
    const auto sleep = core.release_all(owner, 202, 100, "sleep", now);
    ASSERT_TRUE(sleep);
    EXPECT_FALSE(core.screen_gate_open());
    EXPECT_EQ(sleep.value().at("revoking"), "screen");
    const auto retry = core.release_all(owner, 202, 5000, "sleep", now);
    ASSERT_TRUE(retry);
    EXPECT_EQ(retry.value().at("deadline_ms_left"), "100");
    core.report_screen_receiver_retired(now);
    const auto fence = core.pending_retire_fence(ResourceKind::screen);
    ASSERT_TRUE(fence);
    EXPECT_FALSE(core.report_proof(*fence, true, {}, now));
    const auto late = now + std::chrono::milliseconds{101};
    EXPECT_EQ(core.get_resources(owner, late).at("barrier.unproven"), "screen");
    ASSERT_TRUE(core.confirm_screen_retired(owner, 202, grant.value(), attachment, late));
    EXPECT_EQ(core.get_resources(owner, late).at("barrier.outcome"), "released");
}

TEST(ResourceGrants, RestartDuringSleepRequiresFreshIncarnationEvenForSameGeneration) {
    const auto now = Clock::now();
    ResourceGrantCore before(202, nullptr);
    const auto sleep = before.release_all(ConsumerId{1}, 202, 500, "sleep", now);
    ASSERT_TRUE(sleep);
    EXPECT_EQ(sleep.value().at("barrier"), "1");
    ResourceGrantCore after(203, nullptr);
    EXPECT_EQ(after.resume_grants(202, 1, now).error().code(), ErrorCode::ipc_stale_incarnation);
    EXPECT_TRUE(after.barrier_raised());
    EXPECT_EQ(after.get_resources(ConsumerId{1}, now).at("barrier.outcome"), "unproven");
    clear_all_baselines(after);
    EXPECT_FALSE(after.grant_resource(ConsumerId{1}, 203, "audio", 0, 0, {}, now));
    ASSERT_TRUE(after.resume_grants(203, 1, now));
    EXPECT_TRUE(after.grant_resource(ConsumerId{1}, 203, "audio", 0, 0, {}, now));
}

TEST(ResourceGrants, ReplacementInProgressWaitsForOldHoldProof) {
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::pending;
    ResourceGrantCore core(303, &hooks);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(303, 1, t0).has_value());

    const auto g1 = core.grant_resource(ConsumerId{1}, 303, "screen", 0, 0, {}, t0);
    ASSERT_TRUE(g1.has_value());
    const auto op = core.begin_acquire(ResourceKind::screen, t0);
    ASSERT_TRUE(op.has_value());
    EXPECT_TRUE(core.confirm_acquired(op.value(), t0));

    // Replace active grant G1 -> G1 revokes, G2 stays pending_replacement until G1 is proven released.
    const auto g2 = core.grant_resource(ConsumerId{1}, 303, "screen", 0, g1.value(), {{"retire_ms", "2000"}}, t0);
    ASSERT_TRUE(g2.has_value());
    EXPECT_EQ(g2.value(), 2ULL);
    EXPECT_EQ(core.state_of(ResourceKind::screen), ResourceState::revoking);

    const auto snap = core.get_resources(ConsumerId{1}, t0);
    EXPECT_EQ(snap.at("screen.state"), "revoking");
    EXPECT_EQ(snap.at("screen.grant"), "1");
    EXPECT_EQ(snap.at("screen.pending_grant"), "2");

    const auto g2_info = core.get_grant(ConsumerId{1}, 303, "screen", g2.value(), t0);
    ASSERT_TRUE(g2_info.has_value());
    EXPECT_EQ(g2_info.value().at("state"), "pending_replacement");
    EXPECT_EQ(g2_info.value().at("replacing"), "1");

    // Cannot issue a third grant while replacement is in progress (G3).
    EXPECT_EQ(core.grant_resource(ConsumerId{1}, 303, "screen", 0, g2.value(), {}, t0).error().code(),
              ErrorCode::ipc_stale_state);

    // Once G1 is proven released, G2 activates as granted!
    const auto screen_retire = core.pending_retire_fence(ResourceKind::screen);
    ASSERT_TRUE(screen_retire.has_value());
    ASSERT_TRUE(core.report_proof(*screen_retire, true, "revoked", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::screen), ResourceState::granted);
    const auto g1_done = core.get_grant(ConsumerId{1}, 303, "screen", g1.value(), t0);
    const auto g2_done = core.get_grant(ConsumerId{1}, 303, "screen", g2.value(), t0);
    ASSERT_TRUE(g1_done.has_value());
    ASSERT_TRUE(g2_done.has_value());
    EXPECT_EQ(g1_done.value().at("state"), "released");
    EXPECT_EQ(g2_done.value().at("state"), "granted");
}

TEST(ResourceGrants, OwnerLossAndSameConnectionReregistration) {
    StubCredentials creds;
    RecordingEvents events;
    SeqPairingIds ids;
    EmptyPhones phones;
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::pending;

    auto now = Clock::time_point{std::chrono::seconds{500}};
    creds.uids[":1.10"] = 1000;
    creds.owners["org.infotainment.Control"] = ":1.10";

    ControlService service(
        ControlServiceConfig{1000, true, ResourceModePolicy{ResourceMode::managed, "org.infotainment.Control"}, 555},
        ControlServiceDeps{creds, events, ids, phones, nullptr, [&] { return now; }, {}, {}, {}, {}, false, {}, &hooks});

    // Wrong consumer name refused under managed policy seam (row 2).
    creds.owners["org.other.App"] = ":1.10";
    EXPECT_EQ(service.register_consumer(BusName{":1.10"}, BusName{"org.other.App"}).error().code(),
              ErrorCode::ipc_peer_unauthorized);

    // Allowed consumer registers (registration 1).
    const auto reg1 = service.register_consumer(BusName{":1.10"}, BusName{"org.infotainment.Control"});
    ASSERT_TRUE(reg1.has_value());
    EXPECT_EQ(reg1.value().value, 1ULL);

    clear_all_baselines(*service.resource_grants());
    ASSERT_TRUE(service.resume_grants(BusName{":1.10"}, 555, 1).has_value());
    const auto g1 = service.grant_resource(BusName{":1.10"}, 555, "wifi", 0, 0, {});
    ASSERT_TRUE(g1.has_value());
    ASSERT_TRUE(service.resource_grants()->begin_acquire(ResourceKind::wifi, now).has_value());

    // Simulate owner loss of org.infotainment.Control.
    creds.owners.erase("org.infotainment.Control");
    service.refresh_consumer_owner();
    EXPECT_EQ(service.registered_consumer().value, 0ULL);
    EXPECT_TRUE(service.resource_grants()->barrier_raised());
    EXPECT_EQ(service.resource_grants()->barrier_generation(), 2ULL);
    EXPECT_EQ(service.resource_grants()->state_of(ResourceKind::wifi), ResourceState::revoking);

    // Same D-Bus connection (:1.10) reclaims the name and re-registers -> registration 2.
    creds.owners["org.infotainment.Control"] = ":1.10";
    const auto reg2 = service.register_consumer(BusName{":1.10"}, BusName{"org.infotainment.Control"});
    ASSERT_TRUE(reg2.has_value());
    EXPECT_EQ(reg2.value().value, 2ULL);

    // Retries from registration 1's state fail cleanly:
    // - old grant -> PeerUnauthorized (G8) even on the SAME connection;
    // - old barrier -> StaleState (G6).
    EXPECT_EQ(service.get_grant(BusName{":1.10"}, 555, "wifi", g1.value()).error().code(),
              ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(service.revoke_resource(BusName{":1.10"}, 555, "wifi", g1.value(), 1000, "user").error().code(),
              ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(service.resume_grants(BusName{":1.10"}, 555, 1).error().code(),
              ErrorCode::ipc_stale_state);

    // Lower barrier 2; wifi is still revoking from reg 1 -> cannot regrant yet (G3).
    ASSERT_TRUE(service.resume_grants(BusName{":1.10"}, 555, 2).has_value());
    EXPECT_EQ(service.grant_resource(BusName{":1.10"}, 555, "wifi", 0, 0, {}).error().code(),
              ErrorCode::ipc_stale_state);

    // Once proof lands for reg 1's grant, reg 2 can grant wifi and reg 1's retired grant stays foreign.
    const auto reg1_retire = service.resource_grants()->pending_retire_fence(ResourceKind::wifi);
    ASSERT_TRUE(reg1_retire.has_value());
    ASSERT_TRUE(service.resource_grants()->report_proof(*reg1_retire, true, "registration_ended", now).has_value());
    EXPECT_EQ(service.get_grant(BusName{":1.10"}, 555, "wifi", g1.value()).error().code(),
              ErrorCode::ipc_peer_unauthorized);
    const auto g2 = service.grant_resource(BusName{":1.10"}, 555, "wifi", 0, 0, {});
    ASSERT_TRUE(g2.has_value());
    EXPECT_GT(g2.value(), g1.value());
}

TEST(ResourceGrants, CleanupProofsAreFencedBySpecificRetirementOperation) {
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::pending;
    ResourceGrantCore core(404, &hooks);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(404, 1, t0).has_value());

    const auto g1 = core.grant_resource(ConsumerId{1}, 404, "wifi", 0, 0, {}, t0);
    ASSERT_TRUE(g1.has_value());

    // Acquire A under grant 1, end A, accept its cleanup proof.
    const auto op_a = core.begin_acquire(ResourceKind::wifi, t0);
    ASSERT_TRUE(op_a.has_value());
    EXPECT_TRUE(core.confirm_acquired(op_a.value(), t0));
    const auto retire_a = core.end_use(op_a.value(), t0);
    ASSERT_TRUE(retire_a.has_value());
    ASSERT_TRUE(core.report_proof(retire_a.value(), true, "session_ended", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::granted);
    // Duplicate of retire_a is rejected.
    EXPECT_EQ(core.report_proof(retire_a.value(), true, "session_ended", t0).error().code(),
              ErrorCode::ipc_stale_state);

    // Acquire B under the SAME grant 1, end B (pending), then replay A's proof.
    const auto op_b = core.begin_acquire(ResourceKind::wifi, t0);
    ASSERT_TRUE(op_b.has_value());
    EXPECT_TRUE(core.confirm_acquired(op_b.value(), t0));
    const auto retire_b = core.end_use(op_b.value(), t0);
    ASSERT_TRUE(retire_b.has_value());
    EXPECT_NE(retire_b.value().operation, retire_a.value().operation);

    // Stale proof from A MUST NOT satisfy B's cleanup or admit C.
    EXPECT_EQ(core.report_proof(retire_a.value(), true, "session_ended", t0).error().code(),
              ErrorCode::ipc_stale_state);
    EXPECT_FALSE(core.begin_acquire(ResourceKind::wifi, t0).has_value());

    // Revoke grant 1 while B's session-end cleanup is still pending -> allocates new revoke fence.
    const auto rev = core.revoke_resource(ConsumerId{1}, 404, "wifi", g1.value(), 2000, "user", t0);
    ASSERT_TRUE(rev.has_value());
    EXPECT_EQ(rev.value().at("state"), "revoking");
    const auto retire_revoke = core.pending_retire_fence(ResourceKind::wifi);
    ASSERT_TRUE(retire_revoke.has_value());
    EXPECT_NE(retire_revoke->operation, retire_b.value().operation);

    // Stale session-end proof B MUST NOT satisfy the revoke.
    EXPECT_EQ(core.report_proof(retire_b.value(), true, "revoked", t0).error().code(),
              ErrorCode::ipc_stale_state);
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::revoking);

    // Wrong incarnation and wrong registration are rejected.
    OperationFence bad_inc = *retire_revoke;
    bad_inc.grant.incarnation = 999;
    EXPECT_EQ(core.report_proof(bad_inc, true, "revoked", t0).error().code(),
              ErrorCode::ipc_stale_incarnation);
    OperationFence bad_reg = *retire_revoke;
    bad_reg.grant.registration = ConsumerId{2};
    EXPECT_EQ(core.report_proof(bad_reg, true, "revoked", t0).error().code(),
              ErrorCode::ipc_stale_state);

    // Exact correlated revoke fence completes release; duplicate afterward is rejected.
    ASSERT_TRUE(core.report_proof(*retire_revoke, true, "revoked", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::idle);
    EXPECT_EQ(core.report_proof(*retire_revoke, true, "revoked", t0).error().code(),
              ErrorCode::ipc_stale_state);
}

TEST(ResourceGrants, DuplicateConfirmOfActiveOperationIsIdempotent) {
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::pending;
    ResourceGrantCore core(405, &hooks);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(405, 1, t0).has_value());
    ASSERT_TRUE(core.grant_resource(ConsumerId{1}, 405, "audio", 0, 0, {}, t0).has_value());

    const auto op1 = core.begin_acquire(ResourceKind::audio, t0);
    ASSERT_TRUE(op1.has_value());
    EXPECT_TRUE(core.confirm_acquired(op1.value(), t0));
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::active);

    // Identical duplicate confirm of the live active operation is idempotent (no late teardown).
    EXPECT_TRUE(core.confirm_acquired(op1.value(), t0));
    EXPECT_EQ(core.state_of(ResourceKind::audio), ResourceState::active);
    EXPECT_TRUE(hooks.late_effects.empty());

    // A genuinely different/stale operation still triggers retire_late_effect.
    OperationFence stale = op1.value();
    stale.operation += 99;
    EXPECT_FALSE(core.confirm_acquired(stale, t0));
    ASSERT_EQ(hooks.late_effects.size(), 1U);
    EXPECT_EQ(hooks.late_effects.front(), stale);

    // Once end_use starts cleanup, confirming op1 again IS a late effect.
    ASSERT_TRUE(core.end_use(op1.value(), t0).has_value());
    EXPECT_FALSE(core.confirm_acquired(op1.value(), t0));
    ASSERT_EQ(hooks.late_effects.size(), 2U);
    EXPECT_EQ(hooks.late_effects.back(), op1.value());
}

TEST(ResourceGrants, AbsentProofHookFailsClosedOnEndUse) {
    // No proof hooks attached (nullptr): end_use must stay pending until explicit proof.
    ResourceGrantCore core(406, nullptr);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(406, 1, t0).has_value());
    ASSERT_TRUE(core.grant_resource(ConsumerId{1}, 406, "bluetooth", 0, 0, {}, t0).has_value());

    const auto op1 = core.begin_acquire(ResourceKind::bluetooth, t0);
    ASSERT_TRUE(op1.has_value());
    EXPECT_TRUE(core.confirm_acquired(op1.value(), t0));

    const auto retire_fence = core.end_use(op1.value(), t0);
    ASSERT_TRUE(retire_fence.has_value());
    // Must not admit a new acquire without explicit correlated cleanup proof.
    EXPECT_FALSE(core.begin_acquire(ResourceKind::bluetooth, t0).has_value());

    ASSERT_TRUE(core.report_proof(retire_fence.value(), true, "session_ended", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::bluetooth), ResourceState::granted);
    EXPECT_TRUE(core.begin_acquire(ResourceKind::bluetooth, t0).has_value());
}

TEST(ResourceGrants, ManagedModeRejectsLegacyProjectionUnderBarrier) {
    StubCredentials creds;
    RecordingEvents events;
    SeqPairingIds ids;
    EmptyPhones phones;
    creds.uids[":1.10"] = 1000;
    creds.owners[":1.10"] = ":1.10";

    aa::ipc::ProjectionPolicy managed_policy{};
    ControlService managed(
        ControlServiceConfig{1000, true, ResourceModePolicy{ResourceMode::managed, {}}, 606},
        ControlServiceDeps{creds, events, ids, phones, nullptr, {}, {}, &managed_policy});
    ASSERT_TRUE(managed.register_consumer(BusName{":1.10"}, BusName{":1.10"}).has_value());

    // Startup barrier raised: legacy projection_ready and StartProjection are refused.
    EXPECT_EQ(managed.set_projection_mode(BusName{":1.10"}, "projection_ready").error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_FALSE(managed_policy.ready);
    EXPECT_EQ(managed.start_projection(BusName{":1.10"}).error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(managed.state().projection, aa::ipc::ProjectionState::stopped);

    // Even after ResumeGrants or ReleaseAll, legacy projection cannot bypass managed mode.
    ASSERT_TRUE(managed.resume_grants(BusName{":1.10"}, 606, 1).has_value());
    EXPECT_EQ(managed.set_projection_mode(BusName{":1.10"}, "projection_ready").error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(managed.start_projection(BusName{":1.10"}).error().code(),
              ErrorCode::session_illegal_transition);
    ASSERT_TRUE(managed.release_all(BusName{":1.10"}, 606, 1000, "sleep").has_value());
    EXPECT_EQ(managed.set_projection_mode(BusName{":1.10"}, "projection_ready").error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(managed.start_projection(BusName{":1.10"}).error().code(),
              ErrorCode::session_illegal_transition);

    // Standalone behaviour stays unchanged.
    aa::ipc::ProjectionPolicy standalone_policy{};
    ControlService standalone(
        ControlServiceConfig{1000, true},
        ControlServiceDeps{creds, events, ids, phones, nullptr, {}, {}, &standalone_policy});
    ASSERT_TRUE(standalone.register_consumer(BusName{":1.10"}, BusName{":1.10"}).has_value());
    ASSERT_TRUE(standalone.set_projection_mode(BusName{":1.10"}, "projection_ready").has_value());
    EXPECT_TRUE(standalone_policy.ready);
    ASSERT_TRUE(standalone.start_projection(BusName{":1.10"}).has_value());
    EXPECT_EQ(standalone.state().projection, aa::ipc::ProjectionState::projecting);
}

TEST(ResourceGrants, LoadsPolicyFromRow2InstallationModeFile) {
    namespace fs = std::filesystem;
    std::string tmpl = "/tmp/aa-grant-mode-XXXXXX";
    char* created = ::mkdtemp(tmpl.data());
    ASSERT_NE(created, nullptr);
    const fs::path etc_dir{created};
    const fs::path cfg_dir = etc_dir / "android-auto-receiver";
    ASSERT_TRUE(fs::create_directory(cfg_dir));
    ASSERT_EQ(::chmod(etc_dir.c_str(), 0755), 0);
    ASSERT_EQ(::chmod(cfg_dir.c_str(), 0755), 0);

    const auto write_mode = [&](std::string_view text) {
        const fs::path p = cfg_dir / "mode.conf";
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.is_open());
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.close();
        ASSERT_EQ(::chmod(p.c_str(), 0644), 0);
    };

    const int etc_fd = ::open(etc_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    ASSERT_GE(etc_fd, 0);
    const uid_t me = ::getuid();

    // 1. Standalone mode.conf -> standalone policy.
    write_mode("standalone\n");
    int lease = -1;
    const auto standalone = aa::ipc::load_resource_mode_policy(etc_fd, me, false, lease);
    ASSERT_TRUE(standalone.has_value());
    EXPECT_EQ(standalone->mode, ResourceMode::standalone);
    EXPECT_TRUE(standalone->allowed_consumer_name.empty());
    if (lease >= 0) ::close(lease);

    // 2. Managed mode.conf without test flag -> refused.
    write_mode("managed\nconsumer=org.example.Infotainment\n");
    lease = -1;
    EXPECT_FALSE(aa::ipc::load_resource_mode_policy(etc_fd, me, false, lease).has_value());
    EXPECT_EQ(lease, -1);

    // 3. Managed mode.conf with test flag -> managed policy with provisioned consumer name.
    const auto managed = aa::ipc::load_resource_mode_policy(etc_fd, me, true, lease);
    ASSERT_TRUE(managed.has_value());
    EXPECT_EQ(managed->mode, ResourceMode::managed);
    EXPECT_EQ(managed->allowed_consumer_name, "org.example.Infotainment");
    ASSERT_GE(lease, 0);
    ::close(lease);

    // Feed loaded policy into ControlService: only provisioned consumer name is admitted.
    StubCredentials creds;
    RecordingEvents events;
    SeqPairingIds ids;
    EmptyPhones phones;
    creds.uids[":1.10"] = 1000;
    creds.owners["org.example.Infotainment"] = ":1.10";
    creds.owners["org.other.Client"] = ":1.10";
    ControlService service(ControlServiceConfig{1000, true, *managed, 808},
                           ControlServiceDeps{creds, events, ids, phones});
    EXPECT_EQ(service.capabilities().at("resources.mode"), "managed");
    EXPECT_EQ(service.register_consumer(BusName{":1.10"}, BusName{"org.other.Client"}).error().code(),
              ErrorCode::ipc_peer_unauthorized);
    ASSERT_TRUE(service.register_consumer(BusName{":1.10"}, BusName{"org.example.Infotainment"}).has_value());

    // 4. Switching or malformed managed mode.conf -> refused.
    write_mode("switching\n");
    lease = -1;
    EXPECT_FALSE(aa::ipc::load_resource_mode_policy(etc_fd, me, true, lease).has_value());
    write_mode("managed\nconsumer=not_a_bus_name\n");
    EXPECT_FALSE(aa::ipc::load_resource_mode_policy(etc_fd, me, true, lease).has_value());

    ::close(etc_fd);
    std::error_code ec;
    fs::remove_all(etc_dir, ec);
}

TEST(ResourceGrants, BaselineReconciliationProofsAreFencedAcrossQuarantine) {
    ResourceGrantCore core(505, nullptr);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    const auto startup_fence = core.pending_retire_fence(ResourceKind::wifi);
    ASSERT_TRUE(startup_fence.has_value());
    ASSERT_TRUE(core.report_proof(*startup_fence, true, "revoked", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::idle);
    ASSERT_TRUE(core.resume_grants(505, 1, t0).has_value());

    // Subsequent quarantine invalidates the startup baseline proof and blocks grants.
    const auto quarantine_fence = core.report_baseline_quarantine(ResourceKind::wifi);
    ASSERT_TRUE(quarantine_fence.has_value());
    EXPECT_NE(quarantine_fence.value().operation, startup_fence->operation);
    EXPECT_EQ(core.grant_resource(ConsumerId{1}, 505, "wifi", 0, 0, {}, t0).error().code(),
              ErrorCode::ipc_stale_state);

    // Replaying the original startup proof (or an unfenced zero-op proof) MUST fail.
    EXPECT_EQ(core.report_proof(*startup_fence, true, "revoked", t0).error().code(),
              ErrorCode::ipc_stale_state);
    EXPECT_EQ(core.report_baseline_clean(*startup_fence).error().code(),
              ErrorCode::ipc_stale_state);
    const OperationFence zero_op{GrantFence{505, ConsumerId{}, ResourceKind::wifi, 0}, 0};
    EXPECT_EQ(core.report_proof(zero_op, true, "revoked", t0).error().code(),
              ErrorCode::ipc_malformed_request);
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::unproven);
    EXPECT_EQ(core.grant_resource(ConsumerId{1}, 505, "wifi", 0, 0, {}, t0).error().code(),
              ErrorCode::ipc_stale_state);

    // Fresh correlated proof clears quarantine and permits granting; duplicate fails.
    ASSERT_TRUE(core.report_proof(quarantine_fence.value(), true, "revoked", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::idle);
    EXPECT_EQ(core.report_proof(quarantine_fence.value(), true, "revoked", t0).error().code(),
              ErrorCode::ipc_stale_state);
    ASSERT_TRUE(core.grant_resource(ConsumerId{1}, 505, "wifi", 0, 0, {}, t0).has_value());
}

TEST(ResourceGrants, BaselineQuarantineRejectsGrantBearingUnprovenSlotWithoutMutation) {
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::pending;
    ResourceGrantCore core(507, &hooks);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(507, 1, t0).has_value());

    const auto g1 = core.grant_resource(ConsumerId{1}, 507, "wifi", 0, 0, {}, t0);
    ASSERT_TRUE(g1.has_value());
    const auto op = core.begin_acquire(ResourceKind::wifi, t0);
    ASSERT_TRUE(op.has_value());
    EXPECT_TRUE(core.confirm_acquired(op.value(), t0));

    // Deadline 0 immediately enters unproven(deadline_missed) while retaining g1's retirement fence.
    const auto rev = core.revoke_resource(ConsumerId{1}, 507, "wifi", g1.value(), 0, "user", t0);
    ASSERT_TRUE(rev.has_value());
    EXPECT_EQ(rev.value().at("state"), "unproven");
    EXPECT_EQ(rev.value().at("reason"), "deadline_missed");
    const auto retire_fence = core.pending_retire_fence(ResourceKind::wifi);
    ASSERT_TRUE(retire_fence.has_value());
    EXPECT_EQ(retire_fence->grant.grant, g1.value());
    EXPECT_EQ(retire_fence->grant.registration, ConsumerId{1});

    // Baseline quarantine MUST reject a grant-bearing unproven slot without mutating its fence or reason.
    const auto rejected = core.report_baseline_quarantine(ResourceKind::wifi);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), ErrorCode::session_illegal_transition);
    EXPECT_EQ(core.pending_retire_fence(ResourceKind::wifi), retire_fence);
    EXPECT_EQ(core.get_grant(ConsumerId{1}, 507, "wifi", g1.value(), t0).value().at("reason"),
              "deadline_missed");

    // Original retirement fence still resolves the unproven grant cleanly.
    ASSERT_TRUE(core.report_proof(*retire_fence, true, "revoked", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::idle);
}

TEST(ResourceGrants, HardwareBusyAtAcquireReturnsToGrantedAfterProof) {
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::pending;
    ResourceGrantCore core(506, &hooks);
    const auto t0 = Clock::time_point{std::chrono::seconds{100}};

    clear_all_baselines(core);
    ASSERT_TRUE(core.resume_grants(506, 1, t0).has_value());

    const auto g1 = core.grant_resource(ConsumerId{1}, 506, "wifi", 0, 0, {}, t0);
    ASSERT_TRUE(g1.has_value());
    const auto op1 = core.begin_acquire(ResourceKind::wifi, t0);
    ASSERT_TRUE(op1.has_value());

    // Interface busy at acquire: preserve live grant, wait for cleanup proof, then return to granted (§5).
    core.report_hardware_lost(ResourceKind::wifi, "hardware_busy", t0);
    EXPECT_FALSE(core.begin_acquire(ResourceKind::wifi, t0).has_value());

    const auto busy_retire = core.pending_retire_fence(ResourceKind::wifi);
    ASSERT_TRUE(busy_retire.has_value());
    EXPECT_EQ(busy_retire->grant.grant, g1.value());

    ASSERT_TRUE(core.report_proof(*busy_retire, true, "", t0).has_value());
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::granted);
    const auto info = core.get_grant(ConsumerId{1}, 506, "wifi", g1.value(), t0);
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info.value().at("state"), "granted");

    // Retry acquisition under the SAME preserved grant succeeds.
    const auto op2 = core.begin_acquire(ResourceKind::wifi, t0);
    ASSERT_TRUE(op2.has_value());
    EXPECT_NE(op2.value().operation, op1.value().operation);
    EXPECT_TRUE(core.confirm_acquired(op2.value(), t0));
    EXPECT_EQ(core.state_of(ResourceKind::wifi), ResourceState::active);
}

TEST(ResourceGrants, StandaloneRefusesAllGrantMethodsAndKeepsLegacyCaps) {
    StubCredentials creds;
    RecordingEvents events;
    SeqPairingIds ids;
    EmptyPhones phones;
    creds.uids[":1.10"] = 1000;
    creds.owners[":1.10"] = ":1.10";

    ControlService service(ControlServiceConfig{1000, true},
                           ControlServiceDeps{creds, events, ids, phones});

    const auto caps = service.capabilities();
    EXPECT_EQ(caps.at("resources.mode"), "standalone");
    EXPECT_FALSE(caps.contains("resources.control"));
    EXPECT_FALSE(caps.contains("resources.incarnation"));

    const auto legacy = service.legacy_capabilities();
    EXPECT_FALSE(legacy.contains("resources.mode"));
    EXPECT_LE(legacy.size(), 16U);

    ASSERT_TRUE(service.register_consumer(BusName{":1.10"}, BusName{":1.10"}).has_value());
    EXPECT_EQ(service.get_resources(BusName{":1.10"}).error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.grant_resource(BusName{":1.10"}, 1, "wifi", 0, 0, {}).error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.refuse_resource(BusName{":1.10"}, 1, "wifi", 1, "busy").error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.revoke_resource(BusName{":1.10"}, 1, "wifi", 1, 1000, "user").error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.get_grant(BusName{":1.10"}, 1, "wifi", 1).error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.release_all(BusName{":1.10"}, 1, 1000, "sleep").error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.start_session(BusName{":1.10"}, 1, "wired", {7}).error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.list_attached_phones(BusName{":1.10"}).error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.resume_grants(BusName{":1.10"}, 1, 1).error().code(),
              ErrorCode::session_illegal_transition);
}

TEST(ResourceGrants, SessionRequiresOwnerBarrierApprovalAndBothWirelessGrants) {
    StubCredentials creds;
    RecordingEvents events;
    SeqPairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    phones.listed_phones = std::vector<std::map<std::string, std::string>>{
        {{"phone_id", "8"}, {"transport", "wireless"}}};
    const BusName owner{":1.10"};
    const BusName foreign{":1.11"};
    creds.uids[owner.value] = creds.uids[foreign.value] = 1000;
    creds.owners["org.infotainment.Control"] = owner.value;
    ControlService service({1000, true, {ResourceMode::managed, "org.infotainment.Control"}, 555},
                           {creds, events, ids, phones});
    ASSERT_TRUE(service.register_consumer(owner, BusName{"org.infotainment.Control"}));
    clear_all_baselines(*service.resource_grants());
    EXPECT_EQ(service.list_attached_phones(foreign).error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(service.start_session(foreign, 555, "wired", {8}).error().code(), ErrorCode::ipc_peer_unauthorized);
    EXPECT_EQ(service.start_session(owner, 554, "wired", {8}).error().code(), ErrorCode::ipc_stale_incarnation);
    EXPECT_EQ(service.start_session(owner, 555, "wired", {8}).error().code(), ErrorCode::ipc_stale_state);
    ASSERT_TRUE(service.resume_grants(owner, 555, 1));
    EXPECT_EQ(service.start_session(owner, 555, "wired", {8}).error().code(), ErrorCode::ipc_malformed_request);
    EXPECT_EQ(service.start_session(owner, 555, "auto", {8}).error().code(), ErrorCode::ipc_malformed_request);
    ASSERT_TRUE(service.grant_resource(owner, 555, "wifi", 0, 0, {}));
    EXPECT_EQ(service.start_session(owner, 555, "wireless", {8}).error().code(), ErrorCode::ipc_stale_state);
    ASSERT_TRUE(service.grant_resource(owner, 555, "bluetooth", 0, 0, {}));
    ASSERT_TRUE(service.start_session(owner, 555, "wireless", {8}));
    const auto original = service.selected_session();
    EXPECT_EQ(service.start_session(owner, 555, "wireless", {42}).error().code(), ErrorCode::ipc_malformed_request);
    EXPECT_EQ(service.selected_session(), original);
    ASSERT_TRUE(service.grant_resource(owner, 555, "bluetooth", 0, 1, {}));
    EXPECT_FALSE(service.selected_session());
    ASSERT_TRUE(service.start_session(owner, 555, "wireless", {8}));
    creds.owners.clear();
    service.refresh_consumer_owner();
    EXPECT_FALSE(service.selected_session());
}

TEST(BusFlow, ManagedResourceGrantsRoundTripAndSignals) {
    SeqPairingIds ids;
    aa::ipc::test::RecordingPhoneDirectory phones;
    phones.listed_phones = std::vector<std::map<std::string, std::string>>{
        {{"phone_id", "7"}, {"transport", "wired"}}};
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::released;

    auto started = ControlBusService::start(
        ControlServiceConfig{static_cast<std::uint32_t>(::getuid()), true,
                             ResourceModePolicy{ResourceMode::managed, {}}, 9001},
        ControlBusService::Deps{ids, phones, nullptr, {}, {}, {}, {}, false, {}, &hooks});
    ASSERT_TRUE(started.has_value());
    auto& bus_service = started.value();
    clear_all_baselines(*bus_service.service().resource_grants());
    bus_service.service().observe_phones(aa::ipc::ProjectionTransport::wired, {{7}});

    std::atomic<bool> stop{false};
    std::thread pump([&] {
        while (!stop.load()) {
            static_cast<void>(bus_service.cycle(aa::core::Milliseconds{20}));
            if (bus_service.service().selected_session()) {
                bus_service.service().observe_phones(aa::ipc::ProjectionTransport::wired, {});
            }
        }
    });

    auto connected = ControlBusClient::connect(ControlBusClient::Signals::subscribe);
    ASSERT_TRUE(connected.has_value());
    auto& client = connected.value();
    const auto caps = client.get_extended_capabilities();
    ASSERT_TRUE(caps.has_value());
    EXPECT_EQ(caps.value().at("resources.mode"), "managed");
    EXPECT_EQ(caps.value().at("resources.control"), "true");
    EXPECT_EQ(caps.value().at("resources.incarnation"), "9001");

    const auto reg = client.register_consumer(BusName{"org.custom.TestGrantor"});
    ASSERT_TRUE(reg.has_value());

    const auto initial = client.get_resources();
    ASSERT_TRUE(initial.has_value());
    EXPECT_EQ(initial.value().at("barrier"), "1");
    EXPECT_EQ(initial.value().at("incarnation"), "9001");
    EXPECT_EQ(initial.value().at("registration"), std::to_string(reg.value().value));

    // Stale incarnation over the wire maps to ipc_stale_incarnation.
    EXPECT_EQ(client.resume_grants(1234, 1).error().code(), ErrorCode::ipc_stale_incarnation);
    ASSERT_TRUE(client.resume_grants(9001, 1).has_value());
    EXPECT_EQ(caps.value().at("resources.start_session"), "true");
    EXPECT_EQ(caps.value().at("resources.sleep"), "true");
    const auto attached = client.list_attached_phones();
    EXPECT_TRUE(attached && attached.value() == phones.listed_phones.value());
    EXPECT_TRUE(client.start_session(9001, "wired", {7}));
    EXPECT_TRUE(client.start_session(9001, "wired", {}));
    bool changed = false;
    for (int i = 0; i < 8 && !changed; ++i) {
        const auto signal = client.wait_signal(aa::core::Milliseconds{200});
        if (!signal) break;
        changed = signal.value().member == "PhonesChanged";
    }
    EXPECT_TRUE(changed);
    const auto empty = client.list_attached_phones();
    EXPECT_TRUE(empty && empty.value().empty());

    const auto g = client.grant_resource(9001, "wifi", 0, 0, {{"channel", "36"}});
    ASSERT_TRUE(g.has_value());
    EXPECT_EQ(g.value(), 1ULL);

    const auto rev = client.revoke_resource(9001, "wifi", g.value(), 2000, "user");
    ASSERT_TRUE(rev.has_value());
    EXPECT_EQ(rev.value().at("state"), "released");

    const auto info = client.get_grant(9001, "wifi", g.value());
    ASSERT_TRUE(info.has_value());
    EXPECT_EQ(info.value().at("state"), "released");
    EXPECT_EQ(info.value().at("reason"), "revoked");

    const auto rel = client.release_all(9001, 1000, "sleep");
    ASSERT_TRUE(rel.has_value());
    EXPECT_EQ(rel.value().at("barrier"), "2");
    EXPECT_EQ(rel.value().at("outcome"), "released");

    // Verify ResourceChanged signal carried incarnation + registration over D-Bus.
    bool saw_granted = false;
    bool saw_released = false;
    for (int i = 0; i < 16; ++i) {
        const auto sig = client.wait_signal(aa::core::Milliseconds{200});
        if (!sig) break;
        if (sig.value().member == "ResourceChanged" && sig.value().resource == "wifi") {
            EXPECT_EQ(sig.value().incarnation, 9001ULL);
            EXPECT_EQ(sig.value().registration, reg.value());
            if (sig.value().resource_state == "granted" && sig.value().grant_number == 1ULL) saw_granted = true;
            if (sig.value().resource_state == "released" && sig.value().grant_number == 1ULL) saw_released = true;
        }
        if (saw_granted && saw_released) break;
    }
    EXPECT_TRUE(saw_granted);
    EXPECT_TRUE(saw_released);

    ASSERT_TRUE(client.unregister_consumer().has_value());
    stop.store(true);
    pump.join();
}

#ifdef AA_TEST_GRANTOR_PATH
TEST(BusFlow, TestGrantorBinaryDrivesManagedGrants) {
    SeqPairingIds ids;
    EmptyPhones phones;
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::released;

    auto started = ControlBusService::start(
        ControlServiceConfig{static_cast<std::uint32_t>(::getuid()), true,
                             ResourceModePolicy{ResourceMode::managed, {}}, 7777},
        ControlBusService::Deps{ids, phones, nullptr, {}, {}, {}, {}, false, {}, &hooks});
    ASSERT_TRUE(started.has_value());
    auto& bus_service = started.value();
    clear_all_baselines(*bus_service.service().resource_grants());

    std::atomic<bool> stop{false};
    std::thread pump([&] {
        while (!stop.load()) {
            static_cast<void>(bus_service.cycle(aa::core::Milliseconds{20}));
        }
    });

    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(in_pipe), 0);
    ASSERT_EQ(::pipe(out_pipe), 0);
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::execl(AA_TEST_GRANTOR_PATH, AA_TEST_GRANTOR_PATH, "--stdin", nullptr);
        ::_exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);

    const std::string script =
        "resources\n"
        "resume\n"
        "attached\n"
        "start wired 0\n"
        "grant wifi 0 0\n"
        "revoke wifi 1 2000 user\n"
        "get-grant wifi 1\n"
        "release-all 1000 sleep\n"
        "quit\n";
    ASSERT_EQ(::write(in_pipe[1], script.data(), script.size()),
              static_cast<ssize_t>(script.size()));
    ::close(in_pipe[1]);

    std::string output;
    char buf[512];
    ssize_t n = 0;
    while ((n = ::read(out_pipe[0], buf, sizeof(buf))) > 0) {
        output.append(buf, static_cast<std::size_t>(n));
    }
    ::close(out_pipe[0]);

    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0) << output;

    EXPECT_NE(output.find("ok registered consumer_id=1 incarnation=7777"), std::string::npos) << output;
    EXPECT_NE(output.find("ok attached count=0"), std::string::npos) << output;
    EXPECT_NE(output.find("ok start\n"), std::string::npos) << output;
    EXPECT_NE(output.find("ok resume barrier=1"), std::string::npos) << output;
    EXPECT_NE(output.find("ok grant resource=wifi grant=1"), std::string::npos) << output;
    EXPECT_NE(output.find("ok revoke"), std::string::npos) << output;
    EXPECT_NE(output.find("state=released"), std::string::npos) << output;
    EXPECT_NE(output.find("ok release-all"), std::string::npos) << output;
    EXPECT_NE(output.find("barrier=2"), std::string::npos) << output;

    stop.store(true);
    pump.join();
}

TEST(BusFlow, TestGrantorInterruptsIdleStdinOnSigtermAndUnregisters) {
    SeqPairingIds ids;
    EmptyPhones phones;
    StubProofHooks hooks;
    hooks.next_outcome = RetireOutcome::released;

    auto started = ControlBusService::start(
        ControlServiceConfig{static_cast<std::uint32_t>(::getuid()), true,
                             ResourceModePolicy{ResourceMode::managed, {}}, 7778},
        ControlBusService::Deps{ids, phones, nullptr, {}, {}, {}, {}, false, {}, &hooks});
    ASSERT_TRUE(started.has_value());
    auto& bus_service = started.value();
    clear_all_baselines(*bus_service.service().resource_grants());

    std::atomic<bool> stop{false};
    std::thread pump([&] {
        while (!stop.load()) {
            static_cast<void>(bus_service.cycle(aa::core::Milliseconds{20}));
        }
    });

    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(in_pipe), 0);
    ASSERT_EQ(::pipe(out_pipe), 0);
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::execl(AA_TEST_GRANTOR_PATH, AA_TEST_GRANTOR_PATH, "--stdin", nullptr);
        ::_exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);

    // Wait until the idle grantor prints its registration line, keeping stdin open.
    std::string output;
    const auto reg_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (output.find("ok registered") == std::string::npos &&
           std::chrono::steady_clock::now() < reg_deadline) {
        ::pollfd pfd{out_pipe[0], POLLIN, 0};
        if (::poll(&pfd, 1, 100) > 0) {
            char buf[256];
            const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
            if (n > 0) output.append(buf, static_cast<std::size_t>(n));
        }
    }
    ASSERT_NE(output.find("ok registered consumer_id=1 incarnation=7778"), std::string::npos) << output;

    // Send SIGTERM while stdin stays open with no input; grantor must exit cleanly and unregister.
    ASSERT_EQ(::kill(pid, SIGTERM), 0);
    int status = 0;
    pid_t waited = 0;
    const auto exit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (waited == 0 && std::chrono::steady_clock::now() < exit_deadline) {
        waited = ::waitpid(pid, &status, WNOHANG);
        if (waited == 0) std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    if (waited == 0) {
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
    }
    ::close(in_pipe[1]);
    ::close(out_pipe[0]);

    ASSERT_EQ(waited, pid) << "idle grantor did not exit on SIGTERM";
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);

    stop.store(true);
    pump.join();
    EXPECT_EQ(bus_service.service().registered_consumer().value, 0ULL);
}

TEST(BusFlow, ConfirmScreenRetiredOverRealSessionBus) {
    SeqPairingIds ids;
    EmptyPhones phones;
    auto started = ControlBusService::start(
        ControlServiceConfig{static_cast<std::uint32_t>(::getuid()), true,
                             ResourceModePolicy{ResourceMode::managed, {}}, 8888},
        ControlBusService::Deps{ids, phones});
    ASSERT_TRUE(started.has_value());
    auto& bus_service = started.value();
    clear_all_baselines(*bus_service.service().resource_grants());

    std::atomic<bool> stop{false};
    std::thread pump([&] {
        while (!stop.load()) {
            static_cast<void>(bus_service.cycle(aa::core::Milliseconds{10}));
        }
    });
    struct JoinGuard {
        std::atomic<bool>& stop;
        std::thread& t;
        ~JoinGuard() {
            stop.store(true);
            if (t.joinable()) t.join();
        }
    } guard{stop, pump};

    auto client_res = ControlBusClient::connect();
    ASSERT_TRUE(client_res.has_value());
    auto& client = client_res.value();
    const auto caps = client.get_extended_capabilities();
    ASSERT_TRUE(caps.has_value());
    EXPECT_EQ(caps.value().at("contract.semver"), "1.24.0");
    EXPECT_EQ(caps.value().at("resources.screen_gate"), "true");
    const BusName consumer_name{"org.custom.TestScreenConfirm"};
    ASSERT_TRUE(client.request_bus_name(consumer_name).has_value());
    ASSERT_TRUE(client.register_consumer(consumer_name).has_value());
    ASSERT_TRUE(client.resume_grants(8888, 1).has_value());
    const auto grant = client.grant_resource(8888, "screen", 0, 0, {});
    ASSERT_TRUE(grant.has_value());
    EXPECT_EQ(grant.value(), 1ULL);

    // Wrong incarnation and non-retiring attachment fail closed over D-Bus.
    EXPECT_EQ(client.confirm_screen_retired(9999, 1, 1).error().code(),
              ErrorCode::ipc_stale_incarnation);
    EXPECT_EQ(client.confirm_screen_retired(8888, 1, 1).error().code(),
              ErrorCode::ipc_stale_state);
    EXPECT_EQ(client.confirm_screen_retired(8888, 0, 1).error().code(),
              ErrorCode::ipc_malformed_request);

    stop.store(true);
    pump.join();

    // Activate attachment 1 and detach it while pump is stopped, then confirm over D-Bus.
    auto& svc = bus_service.service();
    auto& grants = *svc.resource_grants();
    const auto now = ResourceGrantCore::Clock::now();
    const auto att1 = grants.attach_screen(now);
    ASSERT_EQ(att1, 1ULL);
    ASSERT_TRUE(grants.try_activate_screen(svc.registered_consumer(), now));
    grants.detach_screen(att1, now);
    grants.report_screen_receiver_retired(now);

    stop.store(false);
    pump = std::thread([&] {
        while (!stop.load()) {
            static_cast<void>(bus_service.cycle(aa::core::Milliseconds{10}));
        }
    });
    const auto before = client.get_resources();
    ASSERT_TRUE(before.has_value());
    EXPECT_EQ(before.value().at("screen.retiring_attachment"), "1");
    EXPECT_EQ(before.value().at("screen.gate"), "closed");
    ASSERT_TRUE(client.confirm_screen_retired(8888, 1, 1).has_value());
    const auto after = client.get_resources();
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after.value().at("screen.retiring_attachment"), "0");
    EXPECT_EQ(after.value().at("screen.state"), "granted");

    // Managed Bluetooth D-Bus surface (1.20.0): LookupPhone returns 0 for unknown,
    // rejects malformed MACs, refuses RequestAddPhone and AdoptBondedPhone without BT grant.
    const auto not_found = client.lookup_phone("02:00:00:00:00:01", "02:00:00:00:00:AA");
    ASSERT_TRUE(not_found.has_value());
    EXPECT_EQ(not_found.value().value, 0ULL);
    EXPECT_EQ(client.lookup_phone("bad-mac", "02:00:00:00:00:AA").error().code(),
              ErrorCode::ipc_malformed_request);
    EXPECT_EQ(client.adopt_bonded_phone("02:00:00:00:00:01", "02:00:00:00:00:AA").error().code(),
              ErrorCode::ipc_stale_state);
    EXPECT_EQ(client.request_add_phone().error().code(), ErrorCode::session_illegal_transition);
}
#endif

TEST(ResourceGrants, ManagedScreenGateRequiresActiveGrantAndSerializedRetirement) {
    using namespace std::chrono_literals;
    StubCredentials creds;
    RecordingEvents events;
    SeqPairingIds ids;
    struct WiredPhone final : EmptyPhones {
        aa::core::Result<std::vector<std::map<std::string, std::string>>> list_phones() const override {
            return std::vector<std::map<std::string, std::string>>{
                {{"phone_id", "7"}, {"transport", "wired"}}};
        }
    } phones;
    const BusName owner{":1.10"};
    const BusName name{"org.custom.Consumer"};
    creds.uids[owner.value] = 1000;
    creds.owners[name.value] = owner.value;

    // Standalone refuses ConfirmScreenRetired and omits resources.screen_gate.
    {
        ControlService standalone{{1000, true}, {creds, events, ids, phones}};
        ASSERT_TRUE(standalone.register_consumer(owner, name).has_value());
        EXPECT_FALSE(standalone.capabilities().contains("resources.screen_gate"));
        EXPECT_FALSE(standalone.capabilities().contains("resources.sleep"));
        EXPECT_EQ(standalone.confirm_screen_retired(owner, 1, 1, 1).error().code(),
                  ErrorCode::session_illegal_transition);
    }

    auto now = ResourceGrantCore::Clock::time_point{100s};
    ControlService service{
        {1000, true, ResourceModePolicy{ResourceMode::managed, name.value}, 42},
        {creds, events, ids, phones, nullptr, [&] { return now; }}};
    clear_all_baselines(*service.resource_grants());
    EXPECT_EQ(service.capabilities().at("resources.screen_gate"), "true");
    EXPECT_EQ(service.capabilities().at("display.screen_visible"), "false");
    EXPECT_EQ(service.screen_generation() % 2, 1U);
    EXPECT_FALSE(service.screen_gate_open());

    ASSERT_TRUE(service.register_consumer(owner, name).has_value());
    ASSERT_TRUE(service.resume_grants(owner, 42, 1).has_value());
    ASSERT_TRUE(service.start_session(owner, 42, "wired", {7}).has_value());

    // SetScreenVisible(true) alone never opens the managed gate without a screen grant and attachment.
    ASSERT_TRUE(service.set_screen_visible(owner, true).has_value());
    EXPECT_FALSE(service.try_activate_screen());
    EXPECT_FALSE(service.screen_gate_open());
    EXPECT_EQ(service.screen_generation() % 2, 1U);

    // Grant screen without attachment: gate stays closed.
    const auto screen_grant = service.grant_resource(owner, 42, "screen", 0, 0, {});
    ASSERT_TRUE(screen_grant.has_value());
    EXPECT_EQ(screen_grant.value(), 1ULL);
    EXPECT_FALSE(service.try_activate_screen());
    EXPECT_FALSE(service.screen_gate_open());

    // Attach generation 1 and activate: gate opens.
    const auto att1 = service.on_screen_attached();
    EXPECT_EQ(att1, 1ULL);
    EXPECT_TRUE(service.try_activate_screen());
    EXPECT_TRUE(service.screen_gate_open());
    EXPECT_EQ(service.screen_generation() % 2, 0U);
    auto res = service.get_resources(owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "active");
    EXPECT_EQ(res.value().at("screen.attachment"), "1");
    EXPECT_EQ(res.value().at("screen.retiring_attachment"), "0");
    EXPECT_EQ(res.value().at("screen.gate"), "open");
    // Each open period has its own non-zero input token, reported only while open (#441).
    const auto first_token = service.screen_open_token();
    EXPECT_NE(first_token, 0ULL);
    EXPECT_EQ(res.value().at("screen.open_token"), std::to_string(first_token));
    EXPECT_FALSE(service.capabilities().contains("screen.open_token"));

    // Hide/show via SetScreenVisible keeps the same attachment without requiring ConfirmScreenRetired,
    // and GetResources reflects the effective gate state while hidden and shown.
    ASSERT_TRUE(service.set_screen_visible(owner, false).has_value());
    EXPECT_FALSE(service.screen_gate_open());
    EXPECT_EQ(service.screen_generation() % 2, 1U);
    res = service.get_resources(owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "active");
    EXPECT_EQ(res.value().at("screen.attachment"), "1");
    EXPECT_EQ(res.value().at("screen.gate"), "closed");
    EXPECT_EQ(res.value().at("screen.open_token"), "0");
    ASSERT_TRUE(service.set_screen_visible(owner, true).has_value());
    EXPECT_TRUE(service.screen_gate_open());
    const auto second_token = service.screen_open_token();
    EXPECT_NE(second_token, 0ULL);
    EXPECT_NE(second_token, first_token);
    // A repeated show is not a new open period.
    ASSERT_TRUE(service.set_screen_visible(owner, true).has_value());
    EXPECT_EQ(service.screen_open_token(), second_token);
    EXPECT_EQ(service.screen_generation() % 2, 0U);
    res = service.get_resources(owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.gate"), "open");

    // Detach generation 1 (UI crash) and immediately attach generation 2: waits for ConfirmScreenRetired.
    service.on_screen_detached(att1);
    EXPECT_FALSE(service.screen_gate_open());
    EXPECT_EQ(service.screen_generation() % 2, 1U);
    const auto att2 = service.on_screen_attached();
    EXPECT_EQ(att2, 2ULL);
    EXPECT_FALSE(service.try_activate_screen());
    EXPECT_EQ(service.screen_retiring_attachment(), 1ULL);
    EXPECT_EQ(service.screen_open_token(), 0ULL);

    // Stale/malformed ConfirmScreenRetired calls fail closed and keep generation 2 waiting.
    EXPECT_EQ(service.confirm_screen_retired(owner, 99, 1, 1).error().code(),
              ErrorCode::ipc_stale_incarnation);
    EXPECT_EQ(service.confirm_screen_retired(owner, 42, 0, 1).error().code(),
              ErrorCode::ipc_malformed_request);
    EXPECT_EQ(service.confirm_screen_retired(owner, 42, 1, 0).error().code(),
              ErrorCode::ipc_malformed_request);
    EXPECT_EQ(service.confirm_screen_retired(owner, 42, 99, 1).error().code(),
              ErrorCode::ipc_malformed_request);
    EXPECT_EQ(service.confirm_screen_retired(owner, 42, 1, 2).error().code(),
              ErrorCode::ipc_stale_state);
    EXPECT_FALSE(service.try_activate_screen());

    // Receiver proof alone is not enough (G4).
    service.report_screen_receiver_retired();
    EXPECT_FALSE(service.try_activate_screen());
    EXPECT_EQ(service.screen_retiring_attachment(), 1ULL);

    // Infotainment confirmation completes retirement and lets generation 2 open the gate.
    ASSERT_TRUE(service.confirm_screen_retired(owner, 42, 1, 1).has_value());
    EXPECT_EQ(service.screen_retiring_attachment(), 0ULL);
    EXPECT_TRUE(service.try_activate_screen());
    EXPECT_TRUE(service.screen_gate_open());
    EXPECT_EQ(service.screen_generation() % 2, 0U);

    // Revoke screen removes use at once without ending the managed session; stays revoking until both proofs.
    const auto revoked = service.revoke_resource(owner, 42, "screen", 1, 500, "user");
    ASSERT_TRUE(revoked.has_value());
    EXPECT_EQ(revoked.value().at("state"), "revoking");
    EXPECT_FALSE(service.screen_gate_open());
    EXPECT_EQ(service.screen_open_token(), 0ULL);
    EXPECT_EQ(service.screen_generation() % 2, 1U);
    EXPECT_TRUE(service.selected_session().has_value());
    EXPECT_EQ(service.grant_resource(owner, 42, "screen", 0, 0, {}).error().code(),
              ErrorCode::ipc_stale_state);

    // Deadline expiry moves screen to unproven; late ConfirmScreenRetired + receiver proof settles it.
    now += 1s;
    res = service.get_resources(owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "unproven");
    EXPECT_EQ(res.value().at("screen.reason"), "deadline_missed");
    service.report_screen_receiver_retired();
    ASSERT_TRUE(service.confirm_screen_retired(owner, 42, 1, 2).has_value());
    res = service.get_resources(owner);
    ASSERT_TRUE(res.has_value());
    EXPECT_EQ(res.value().at("screen.state"), "idle");
    EXPECT_EQ(res.value().at("screen.retiring_attachment"), "0");

    // Re-registration gets a new registration id: confirming old registration's grant fails PeerUnauthorized.
    ASSERT_TRUE(service.unregister_consumer(owner).has_value());
    ASSERT_TRUE(service.register_consumer(owner, name).has_value());
    EXPECT_EQ(service.confirm_screen_retired(owner, 42, 1, 2).error().code(),
              ErrorCode::ipc_peer_unauthorized);
}

TEST(ResourceGrants, StandaloneRefusesAdoptAndLookupPhone) {
    StubCredentials creds;
    const BusName owner{":1.90"};
    const BusName name{"org.example.Standalone"};
    creds.uids[owner.value] = 1000;
    creds.owners[name.value] = owner.value;
    RecordingEvents events;
    SeqPairingIds ids;
    EmptyPhones phones;

    ControlServiceConfig cfg{};
    cfg.session_unix_uid = 1000;
    ControlService service{cfg, {creds, events, ids, phones}};
    ASSERT_TRUE(service.register_consumer(owner, name).has_value());
    EXPECT_EQ(service.adopt_bonded_phone(owner, "02:00:00:00:00:01", "02:00:00:00:00:AA").error().code(),
              ErrorCode::session_illegal_transition);
    EXPECT_EQ(service.lookup_phone(owner, "02:00:00:00:00:01", "02:00:00:00:00:AA").error().code(),
              ErrorCode::session_illegal_transition);
}

TEST(ResourceGrants, FailedAdoptionRetractionStaysInvisibleUntilRecovered) {
    StubCredentials creds;
    const BusName owner{":1.91"};
    const BusName name{"org.example.Managed"};
    creds.uids[owner.value] = 1000;
    creds.owners[name.value] = owner.value;
    RecordingEvents events;
    SeqPairingIds ids;

    struct FlakyAdoptPhones final : EmptyPhones {
        bool fail_retract{true};
        bool retracted{false};
        bool pending{false};
        aa::helper::PeerIdentity peer{"02:00:00:00:00:01", "02:00:00:00:00:AA"};
        aa::core::Result<aa::core::PhoneId> lookup_wireless(const aa::helper::PeerIdentity&) const override {
            return aa::core::PhoneId{0}; // pending rows are never exposed
        }
        aa::core::Result<aa::core::PhoneId> adopt_wireless(const aa::helper::PeerIdentity&, std::uint64_t) override {
            pending = true;
            return aa::core::PhoneId{7};
        }
        std::vector<PendingAdoption> pending_adoptions() const override {
            if (!pending) return {};
            return {{aa::core::PhoneId{7}, peer, 999}};
        }
        aa::core::Result<void> retract_adopted(aa::core::PhoneId) override {
            if (fail_retract) return aa::Error{ErrorCode::trust_store_io};
            pending = false;
            retracted = true;
            return {};
        }
    } phones;

    struct FailingCommitConfirmation final : aa::helper::Confirmation {
        aa::core::Result<void> confirmed(aa::core::ConsumerId, aa::core::PairingRequestId) override { return {}; }
        aa::core::Result<void> cancel(aa::core::ConsumerId, aa::core::PairingRequestId) override { return {}; }
        void teardown(aa::core::ConsumerId) override {}
        aa::helper::RevocationAttempt forgotten_v1(const aa::helper::RevocationV1&,
                                                   const aa::helper::RevocationProgress&) override { return {}; }
        aa::core::Result<std::uint64_t> prepare_adopt(aa::core::ConsumerId, aa::core::PairingRequestId,
                                                      const aa::helper::PeerIdentity&) override { return 999ULL; }
        aa::core::Result<void> provisional_adopt(aa::core::ConsumerId, aa::core::PairingRequestId,
                                                 std::uint64_t) override { return {}; }
        aa::core::Result<void> commit_adopt(aa::core::ConsumerId, aa::core::PairingRequestId,
                                            std::uint64_t, std::uint64_t) override {
            return aa::Error{ErrorCode::helper_unavailable};
        }
        aa::core::Result<bool> adopt_committed(const aa::helper::PeerIdentity&) override { return false; }
    } confirmation;

    ControlServiceConfig cfg{};
    cfg.session_unix_uid = 1000;
    cfg.resource_mode = {aa::ipc::ResourceMode::managed, name.value};
    cfg.resource_incarnation = 55;
    ControlService service{cfg, {creds, events, ids, phones, &confirmation}};
    ASSERT_TRUE(service.register_consumer(owner, name).has_value());
    auto& grants = *service.resource_grants();
    for (const auto kind : aa::ipc::kAllResources) {
        ASSERT_TRUE(grants.report_baseline_clean(*grants.pending_retire_fence(kind)));
    }
    ASSERT_TRUE(service.resume_grants(owner, 55, 1).has_value());
    ASSERT_TRUE(service.grant_resource(owner, 55, "bluetooth", 0, 0, {}).has_value());

    // Commit fails and initial retraction fails: row stays pending and invisible.
    EXPECT_FALSE(service.adopt_bonded_phone(owner, "02:00:00:00:00:01", "02:00:00:00:00:AA").has_value());
    EXPECT_TRUE(phones.pending);
    EXPECT_FALSE(phones.retracted);
    EXPECT_EQ(service.lookup_phone(owner, "02:00:00:00:00:01", "02:00:00:00:00:AA").value().value, 0ULL);

    // Once disk I/O recovers, LookupPhone/recovery durably retracts the pending row.
    phones.fail_retract = false;
    EXPECT_EQ(service.lookup_phone(owner, "02:00:00:00:00:01", "02:00:00:00:00:AA").value().value, 0ULL);
    EXPECT_FALSE(phones.pending);
    EXPECT_TRUE(phones.retracted);
}

TEST(ResourceGrants, CommittedAdoptionSurvivesFinalizeFailureAndUnavailableHelperDuringReconcile) {
    using namespace std::chrono_literals;
    StubCredentials creds;
    const BusName owner{":1.92"};
    const BusName name{"org.example.ManagedReconcile"};
    creds.uids[owner.value] = 1000;
    creds.owners[name.value] = owner.value;
    RecordingEvents events;
    SeqPairingIds ids;
    auto now = std::chrono::steady_clock::now();

    struct FinalizeFlakyPhones final : EmptyPhones {
        bool fail_finalize{true};
        bool pending{false};
        bool finalized{false};
        aa::helper::PeerIdentity peer{"02:00:00:00:00:01", "02:00:00:00:00:AA"};
        aa::core::Result<aa::core::PhoneId> lookup_wireless(const aa::helper::PeerIdentity& p) const override {
            return (finalized && p == peer) ? aa::core::PhoneId{9} : aa::core::PhoneId{0};
        }
        aa::core::Result<aa::core::PhoneId> adopt_wireless(const aa::helper::PeerIdentity&, std::uint64_t) override {
            pending = true;
            return aa::core::PhoneId{9};
        }
        aa::core::Result<void> finalize_adopted(aa::core::PhoneId, std::uint64_t) override {
            if (fail_finalize) return aa::Error{ErrorCode::trust_store_io};
            pending = false;
            finalized = true;
            return {};
        }
        std::vector<PendingAdoption> pending_adoptions() const override {
            if (!pending) return {};
            return {{aa::core::PhoneId{9}, peer, 777}};
        }
        std::optional<std::vector<aa::helper::PeerIdentity>> approved_wireless() const override {
            if (finalized) return std::vector<aa::helper::PeerIdentity>{peer};
            return std::vector<aa::helper::PeerIdentity>{};
        }
    } phones;

    struct ReconcilingConfirmation final : aa::helper::Confirmation {
        bool commit_status_unavailable{false};
        int reconcile_calls{0};
        std::vector<aa::helper::PeerIdentity> last_reconciled{};
        bool reconciles() const override { return true; }
        aa::core::Result<std::uint64_t> reconcile_bonds(const std::vector<aa::helper::PeerIdentity>& approved,
                                                        bool) override {
            ++reconcile_calls;
            last_reconciled = approved;
            return 0ULL;
        }
        aa::core::Result<void> confirmed(aa::core::ConsumerId, aa::core::PairingRequestId) override { return {}; }
        aa::core::Result<void> cancel(aa::core::ConsumerId, aa::core::PairingRequestId) override { return {}; }
        void teardown(aa::core::ConsumerId) override {}
        aa::helper::RevocationAttempt forgotten_v1(const aa::helper::RevocationV1&,
                                                   const aa::helper::RevocationProgress&) override { return {}; }
        aa::core::Result<std::uint64_t> prepare_adopt(aa::core::ConsumerId, aa::core::PairingRequestId,
                                                      const aa::helper::PeerIdentity&) override { return 777ULL; }
        aa::core::Result<void> provisional_adopt(aa::core::ConsumerId, aa::core::PairingRequestId,
                                                 std::uint64_t) override { return {}; }
        aa::core::Result<void> commit_adopt(aa::core::ConsumerId, aa::core::PairingRequestId,
                                            std::uint64_t, std::uint64_t) override { return {}; }
        aa::core::Result<bool> adopt_committed(const aa::helper::PeerIdentity&) override {
            if (commit_status_unavailable) return aa::Error{ErrorCode::helper_unavailable};
            return true;
        }
    } confirmation;

    ControlServiceConfig cfg{};
    cfg.session_unix_uid = 1000;
    cfg.resource_mode = {aa::ipc::ResourceMode::managed, name.value};
    cfg.resource_incarnation = 56;
    ControlService service{cfg, {creds, events, ids, phones, &confirmation, [&] { return now; }}};
    ASSERT_TRUE(service.register_consumer(owner, name).has_value());
    auto& grants = *service.resource_grants();
    for (const auto kind : aa::ipc::kAllResources) {
        ASSERT_TRUE(grants.report_baseline_clean(*grants.pending_retire_fence(kind)));
    }
    ASSERT_TRUE(service.resume_grants(owner, 56, 1).has_value());
    ASSERT_TRUE(service.grant_resource(owner, 56, "bluetooth", 0, 0, {}).has_value());
    const int initial_reconciles = confirmation.reconcile_calls;

    // Helper commits durably, then local finalize_adopted fails (EIO).
    EXPECT_EQ(service.adopt_bonded_phone(owner, "02:00:00:00:00:01", "02:00:00:00:00:AA").error().code(),
              ErrorCode::trust_store_io);
    EXPECT_TRUE(phones.pending);
    EXPECT_FALSE(phones.finalized);

    // Reconciliation must be deferred while finalize_adopted still fails (must NOT demote committed bond).
    now += 2s;
    service.refresh_consumer_owner();
    EXPECT_EQ(confirmation.reconcile_calls, initial_reconciles);

    // Reconciliation must also be deferred while AdoptCommittedV1 is transiently unavailable.
    confirmation.commit_status_unavailable = true;
    phones.fail_finalize = false;
    now += 2s;
    service.refresh_consumer_owner();
    EXPECT_EQ(confirmation.reconcile_calls, initial_reconciles);
    EXPECT_TRUE(phones.pending);

    // Once helper is reachable and finalize_adopted succeeds, row finalizes and reconcile includes it.
    confirmation.commit_status_unavailable = false;
    now += 2s;
    service.refresh_consumer_owner();
    EXPECT_FALSE(phones.pending);
    EXPECT_TRUE(phones.finalized);
    EXPECT_EQ(confirmation.reconcile_calls, initial_reconciles + 1);
    ASSERT_EQ(confirmation.last_reconciled.size(), 1U);
    EXPECT_EQ(confirmation.last_reconciled.front().address, "02:00:00:00:00:01");
    EXPECT_EQ(service.lookup_phone(owner, "02:00:00:00:00:01", "02:00:00:00:00:AA").value().value, 9ULL);
}

} // namespace
