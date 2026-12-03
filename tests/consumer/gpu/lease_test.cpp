// SPDX-License-Identifier: GPL-3.0-or-later
#include "GpuFakes.hpp"

#include <aa/consumer/gpu/FrameLease.hpp>
#include <aa/consumer/gpu/Supervisor.hpp>

#include <gtest/gtest.h>

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <future>
#include <set>
#include <thread>

namespace aa::consumer::gpu {
namespace {

using namespace std::chrono_literals;
using test::FakeBackend;
using test::FakeClock;
using test::FakeFences;

constexpr std::uint64_t kStream = 7;
constexpr std::uint64_t kGeneration = 11;

class LeaseTest : public ::testing::Test {
protected:
    void SetUp() override { pool = make_pool(8); }

    std::shared_ptr<CapturePool> make_pool(std::uint32_t buffers, CapturePoolConfig config = {}) {
        auto layout = derive_layout(entry(), 1920, 1088);
        auto check = check_pool(*layout, test::test_pool(buffers));
        EXPECT_FALSE(check.refusal);
        config.stream_id = kStream;
        config.capture_generation = kGeneration;
        return CapturePool::create(config, std::move(check.buffers), {backend, fences, clock.fn()});
    }

    static LayoutEntry entry() {
        auto value = test::test_entry();
        value.progress_reserve = 0;
        return value;
    }

    static FrameIdentity id(std::uint32_t index, std::uint64_t frame = 1) {
        return FrameIdentity{kStream, kGeneration, index, frame, frame, frame * 1000};
    }

    FrameLease acquire(std::uint32_t index) {
        auto result = pool->acquire(id(index), ResolvedColour{});
        EXPECT_TRUE(std::holds_alternative<FrameLease>(result));
        return std::get<FrameLease>(std::move(result));
    }

    Refusal refused(std::uint32_t index, ResolvedColour colour = {}) {
        auto result = pool->acquire(id(index), colour);
        EXPECT_TRUE(std::holds_alternative<Refusal>(result));
        return std::holds_alternative<Refusal>(result) ? std::get<Refusal>(result) : Refusal{};
    }

    SyncFd fence(FenceStatus status) {
        auto adopted = SyncFd::adopt(test::make_fd());
        EXPECT_TRUE(adopted);
        fences->set(adopted->get(), status);
        return std::move(*adopted);
    }

    std::shared_ptr<FakeBackend> backend{std::make_shared<FakeBackend>()};
    std::shared_ptr<FakeFences> fences{std::make_shared<FakeFences>()};
    FakeClock clock;
    std::shared_ptr<CapturePool> pool;
};

TEST_F(LeaseTest, LeaseCarriesTheQualifiedDescriptorAndIdentity) {
    ResolvedColour colour;
    colour.matrix = ColourMatrix::bt601;
    auto result = pool->acquire(id(2, 55), colour);
    ASSERT_TRUE(std::holds_alternative<FrameLease>(result));
    const auto& lease = std::get<FrameLease>(result);
    EXPECT_EQ(lease.frame().identity, id(2, 55));
    EXPECT_EQ(lease.frame().colour, colour);
    EXPECT_EQ(lease.frame().planes[1].offset, 2211840U);
    EXPECT_EQ(lease.frame().layout_source, LayoutSource::qualified);
    EXPECT_EQ(pool->owner_of(2), BufferOwner::presenter);
}

TEST_F(LeaseTest, UnusedReturnRequeuesExactlyOnce) {
    {
        auto lease = acquire(0);
        std::move(lease).return_unused();
        std::move(lease).return_unused(); // a second return is a no-op on a spent lease
    }
    EXPECT_EQ(backend->total_requeues(), 0U); // the lease side never calls the backend
    EXPECT_EQ(pool->owner_of(0), BufferOwner::returning);
    pool->poll();
    pool->poll();
    EXPECT_EQ(backend->requeues_of(0), 1U);
    EXPECT_EQ(pool->owner_of(0), BufferOwner::decoder);
}

TEST_F(LeaseTest, DestroyingAnUnusedLeaseReturnsIt) {
    { auto lease = acquire(1); }
    pool->poll();
    EXPECT_EQ(backend->requeues_of(1), 1U);
    EXPECT_FALSE(pool->fault());
}

TEST_F(LeaseTest, MovedFromLeaseOwnsNothing) {
    auto lease = acquire(1);
    {
        FrameLease moved{std::move(lease)};
        std::move(moved).return_unused();
    }
    pool->poll();
    EXPECT_EQ(backend->requeues_of(1), 1U);
}

TEST_F(LeaseTest, SubmittedWithoutRetirementQuarantinesAndFaults) {
    {
        auto lease = acquire(3);
        lease.mark_submitted(1);
    }
    EXPECT_EQ(backend->total_requeues(), 0U);
    EXPECT_EQ(pool->owner_of(3), BufferOwner::quarantined);
    EXPECT_EQ(pool->fault(), (Refusal{GpuRefusal::generation_faulted, "lease_dropped_unfenced"}));
    EXPECT_EQ(pool->counters().lease_dropped_unfenced, 1U);
    EXPECT_EQ(pool->counters().buffers_quarantined, 1U);
    // A faulted generation hands out nothing and requeues nothing.
    EXPECT_EQ(refused(4).code, GpuRefusal::generation_faulted);
    EXPECT_EQ(pool->owner_of(4), BufferOwner::idle);
    EXPECT_EQ(backend->total_requeues(), 0U);
}

TEST_F(LeaseTest, SubmittedEvenWhenTheBindFails) {
    auto lease = acquire(3);
    lease.mark_submitted(1);   // before the import call
    lease.report_import(false); // which then failed
    std::move(lease).return_unused(); // illegal once submitted
    EXPECT_EQ(pool->owner_of(3), BufferOwner::quarantined);
    EXPECT_EQ(pool->counters().lease_misuse, 1U);
    EXPECT_EQ(backend->total_requeues(), 0U);
}

TEST_F(LeaseTest, SignalledFenceRequeuesOnPollOnly) {
    auto lease = acquire(0);
    lease.mark_submitted(1);
    auto sync = fence(FenceStatus::pending);
    const int fd = sync.get();
    std::move(lease).retire(std::move(sync));
    EXPECT_EQ(pool->owner_of(0), BufferOwner::retiring);
    pool->poll();
    EXPECT_EQ(backend->total_requeues(), 0U);
    clock.advance(12ms);
    fences->set(fd, FenceStatus::signalled);
    pool->poll();
    pool->poll();
    EXPECT_EQ(backend->requeues_of(0), 1U);
    EXPECT_EQ(pool->owner_of(0), BufferOwner::decoder);
    const auto counters = pool->counters();
    ASSERT_TRUE(counters.fence_wait_ms_p50);
    EXPECT_DOUBLE_EQ(*counters.fence_wait_ms_p50, 12.0);
    EXPECT_EQ(counters.retired_bytes, 0U);
}

TEST_F(LeaseTest, ErroredAndInvalidFencesAreNeverSignalled) {
    for (const auto status : {FenceStatus::error, FenceStatus::invalid}) {
        pool = make_pool(8);
        backend->requeued.clear();
        auto lease = acquire(0);
        lease.mark_submitted(1);
        std::move(lease).retire(fence(status));
        pool->poll();
        EXPECT_EQ(pool->owner_of(0), BufferOwner::quarantined);
        EXPECT_EQ(pool->counters().fences_errored, 1U);
        EXPECT_EQ(pool->fault()->cause, status == FenceStatus::error ? "fence_error" : "fence_invalid");
        EXPECT_EQ(backend->total_requeues(), 0U);
        EXPECT_GT(pool->counters().retired_bytes, 0U);
    }
}

TEST_F(LeaseTest, PendingFenceTimesOutAtTheWatchdogLimit) {
    auto lease = acquire(0);
    lease.mark_submitted(1);
    std::move(lease).retire(fence(FenceStatus::pending));
    clock.advance(499ms);
    pool->poll();
    EXPECT_EQ(pool->owner_of(0), BufferOwner::retiring);
    clock.advance(1ms);
    pool->poll();
    EXPECT_EQ(pool->owner_of(0), BufferOwner::quarantined);
    EXPECT_EQ(pool->counters().fence_timeouts, 1U);
    EXPECT_EQ(pool->fault()->cause, "fence_timeout");
    EXPECT_EQ(backend->total_requeues(), 0U);
}

constexpr ContextFinishWitness finished_on(GraphicsContextId context) { return {context, true, true, true, false}; }

TEST_F(LeaseTest, ContextProofOnlyFromALiveFinishedContext) {
    auto lease = acquire(0);
    lease.mark_submitted(1);
    EXPECT_FALSE(lease.finished({0, true, true, true, false}));
    EXPECT_FALSE(lease.finished({1, false, true, true, false}));
    EXPECT_FALSE(lease.finished({1, true, false, true, false}));
    EXPECT_FALSE(lease.finished({1, true, true, false, false}));
    EXPECT_FALSE(lease.finished({1, true, true, true, true}));
    EXPECT_TRUE(lease.finished(finished_on(1)));
    std::move(lease).retire(*lease.finished(finished_on(1)));
}

TEST_F(LeaseTest, ContextProofsMustCoverEveryParticipatingContext) {
    auto lease = acquire(0);
    lease.mark_submitted(1);
    lease.mark_submitted(2);
    std::vector<ContextFinished> proofs;
    proofs.push_back(*lease.finished(finished_on(1)));
    proofs.push_back(*lease.finished(finished_on(2)));
    std::move(lease).retire(std::move(proofs));
    pool->poll();
    EXPECT_EQ(backend->requeues_of(0), 1U);

    auto partial = acquire(1);
    partial.mark_submitted(1);
    partial.mark_submitted(2);
    std::move(partial).retire(*partial.finished(finished_on(1)));
    EXPECT_EQ(pool->owner_of(1), BufferOwner::quarantined);
    EXPECT_EQ(pool->fault()->cause, "context_proof_missing");
    EXPECT_EQ(backend->requeues_of(1), 0U);
}

// Review P1-1: a proof taken before a redraw on the same context is stale.
TEST_F(LeaseTest, ProofTakenBeforeARedrawIsStale) {
    auto lease = acquire(0);
    lease.mark_submitted(1);
    auto early = lease.finished(finished_on(1));
    ASSERT_TRUE(early);
    lease.mark_submitted(1); // redraw: new GPU work the early proof does not cover
    std::move(lease).retire(*early);
    pool->poll();
    EXPECT_EQ(backend->total_requeues(), 0U);
    EXPECT_EQ(pool->owner_of(0), BufferOwner::quarantined);
    EXPECT_EQ(pool->fault()->cause, "context_proof_missing");
}

TEST_F(LeaseTest, ProofAfterTheLatestRedrawCovers) {
    auto lease = acquire(0);
    lease.mark_submitted(1);
    lease.mark_submitted(1);
    auto proof = lease.finished(finished_on(1));
    std::move(lease).retire(*proof);
    pool->poll();
    EXPECT_EQ(backend->requeues_of(0), 1U);
    EXPECT_FALSE(pool->fault());
}

// Review P1-1: a proof never covers another lease, even on the same context.
TEST_F(LeaseTest, ProofFromAnotherLeaseCoversNothing) {
    auto a = acquire(0);
    auto b = acquire(1);
    a.mark_submitted(1);
    b.mark_submitted(1);
    auto proof_b = b.finished(finished_on(1));
    std::move(a).retire(*proof_b);
    pool->poll();
    EXPECT_EQ(pool->owner_of(0), BufferOwner::quarantined);
    EXPECT_EQ(backend->requeues_of(0), 0U);
    std::move(b).retire(*b.finished(finished_on(1)));
}

TEST_F(LeaseTest, ProofFromALeaseOfTheSameSlotEarlierCoversNothing) {
    auto first = acquire(0);
    first.mark_submitted(1);
    auto old_proof = first.finished(finished_on(1));
    std::move(first).retire(*first.finished(finished_on(1)));
    pool->poll();
    ASSERT_EQ(backend->requeues_of(0), 1U);
    auto second = acquire(0); // same buffer, new lease
    second.mark_submitted(1);
    std::move(second).retire(*old_proof);
    pool->poll();
    EXPECT_EQ(pool->owner_of(0), BufferOwner::quarantined);
    EXPECT_EQ(backend->requeues_of(0), 1U);
}

// Review P1-2: a fault found later in the same poll cancels returns staged
// earlier in it.
TEST_F(LeaseTest, FaultLaterInAPollCancelsAnEarlierReturn) {
    auto a = acquire(0);
    auto b = acquire(1);
    a.mark_submitted(1);
    b.mark_submitted(1);
    std::move(a).retire(fence(FenceStatus::signalled)); // slot 0 polled first
    std::move(b).retire(fence(FenceStatus::error));
    pool->poll();
    EXPECT_EQ(backend->total_requeues(), 0U);
    EXPECT_EQ(pool->owner_of(0), BufferOwner::idle);
    EXPECT_EQ(pool->owner_of(1), BufferOwner::quarantined);
}

TEST_F(LeaseTest, FaultCancelsAReturnFromTheRenderThread) {
    auto a = acquire(0);
    std::thread render([&a] { std::move(a).return_unused(); });
    render.join();
    EXPECT_EQ(backend->total_requeues(), 0U);
    pool->fault_generation(Refusal{GpuRefusal::generation_faulted, "decoder_error"});
    pool->poll();
    EXPECT_EQ(backend->total_requeues(), 0U);
    EXPECT_EQ(pool->owner_of(0), BufferOwner::idle);
}

// Review P1-2: shutdown stops admission before it polls, so a fence it sees
// signalled is never requeued into a pool being torn down.
TEST_F(LeaseTest, ShutdownStopsAdmissionBeforePolling) {
    auto lease = acquire(0);
    lease.mark_submitted(1);
    std::move(lease).retire(fence(FenceStatus::signalled));
    EXPECT_EQ(pool->shutdown(clock.now() + 1s), CapturePool::Teardown::reclaimed);
    EXPECT_EQ(backend->total_requeues(), 0U);
    EXPECT_EQ(pool->owner_of(0), BufferOwner::idle);
}

// Blocks inside requeue until released, and records what shutdown had closed
// while the requeue was in flight.
class GatedBackend final : public PoolBackend {
public:
    void requeue(std::uint32_t) override {
        std::unique_lock lock{mutex};
        entered = true;
        changed.notify_all();
        changed.wait(lock, [this] { return released; });
        closed_while_requeuing = closed.size();
        ++requeues;
    }
    void close_fd(int fd) override {
        const std::lock_guard lock{mutex};
        closed.push_back(fd);
    }
    std::mutex mutex;
    std::condition_variable changed;
    bool entered{};
    bool released{};
    std::size_t closed_while_requeuing{};
    std::size_t requeues{};
    std::vector<int> closed;
};

// Review P1-2: shutdown never reclaims while a requeue is in flight.
TEST_F(LeaseTest, ShutdownWaitsForAnInFlightRequeue) {
    auto gated = std::make_shared<GatedBackend>();
    auto check = check_pool(*derive_layout(entry(), 1920, 1088), test::test_pool(8));
    CapturePoolConfig config;
    config.stream_id = kStream;
    config.capture_generation = kGeneration;
    pool = CapturePool::create(config, std::move(check.buffers), {gated, fences, clock.fn()});
    { auto lease = acquire(0); } // returning
    std::thread decode([this] { pool->poll(); });
    {
        std::unique_lock lock{gated->mutex};
        gated->changed.wait(lock, [&] { return gated->entered; });
    }
    std::atomic<bool> finished{false};
    std::thread teardown([&] {
        EXPECT_EQ(pool->shutdown(clock.now() + 1s), CapturePool::Teardown::reclaimed);
        finished = true;
    });
    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(finished.load());
    {
        const std::lock_guard lock{gated->mutex};
        EXPECT_TRUE(gated->closed.empty());
        gated->released = true;
    }
    gated->changed.notify_all();
    decode.join();
    teardown.join();
    EXPECT_EQ(gated->closed_while_requeuing, 0U);
    EXPECT_EQ(gated->requeues, 1U);
    EXPECT_EQ(gated->closed.size(), 8U);
}

std::shared_ptr<CapturePool> gated_pool(const std::shared_ptr<PoolBackend>& backend,
                                        const std::shared_ptr<FenceProbe>& fences, const FakeClock& clock) {
    auto entry = test::test_entry();
    entry.progress_reserve = 0;
    auto check = check_pool(*derive_layout(entry, 1920, 1088), test::test_pool(8));
    CapturePoolConfig config;
    config.stream_id = kStream;
    config.capture_generation = kGeneration;
    return CapturePool::create(config, std::move(check.buffers), {backend, fences, clock.fn()});
}

// Bot P1 / #297 F1: a fault or stop that arrives while the first QBUF of a
// return batch is blocked cancels the rest of the batch. Fault reporting
// never waits on the wedged backend call.
class ReturnBatchFault : public LeaseTest, public ::testing::WithParamInterface<int> {};

TEST_P(ReturnBatchFault, OnlyTheIssuedRequeueHappens) {
    auto gated = std::make_shared<GatedBackend>();
    pool = gated_pool(gated, fences, clock);
    auto submitted = acquire(2);
    submitted.mark_submitted(1);
    {
        // Acquire both before releasing either: an acquire flushes pending
        // returns, which would block this thread in the gated backend.
        auto first = acquire(0);
        auto second = acquire(1);
    } // both returning, none issued yet
    std::thread decode([this] { pool->poll(); });
    {
        std::unique_lock lock{gated->mutex};
        gated->changed.wait(lock, [&] { return gated->entered; });
    }
    // Raised while requeue(0) is blocked inside the backend.
    auto raised = std::async(std::launch::async, [&] {
        switch (GetParam()) {
        case 0: pool->fault_generation(Refusal{GpuRefusal::generation_faulted, "decoder_error"}); break;
        case 1: pool->stop_admission(); break;
        default: { auto dropped = std::move(submitted); } break; // render-side lease fault
        }
    });
    const bool returned = raised.wait_for(2s) == std::future_status::ready;
    {
        const std::lock_guard lock{gated->mutex};
        gated->released = true;
    }
    gated->changed.notify_all();
    decode.join();
    raised.wait();
    EXPECT_TRUE(returned) << "fault reporting waited on the blocked backend call";
    EXPECT_EQ(gated->requeues, 1U);
    EXPECT_EQ(pool->owner_of(0), BufferOwner::decoder);
    EXPECT_EQ(pool->owner_of(1), BufferOwner::idle);
    EXPECT_EQ(pool->counters().requeues, 1U);
    pool->poll();
    EXPECT_EQ(gated->requeues, 1U);
}

INSTANTIATE_TEST_SUITE_P(FaultStopOrDrop, ReturnBatchFault, ::testing::Values(0, 1, 2));

// #297 F4: a proof from another pool covers nothing, even when its index,
// token, context and submission number all match.
TEST_F(LeaseTest, ProofFromAnotherPoolCoversNothing) {
    auto other = make_pool(8);
    auto mine = acquire(0);
    auto result = other->acquire(id(0), ResolvedColour{});
    ASSERT_TRUE(std::holds_alternative<FrameLease>(result));
    auto& theirs = std::get<FrameLease>(result);
    mine.mark_submitted(1);
    theirs.mark_submitted(1);
    auto foreign = theirs.finished(finished_on(1));
    ASSERT_TRUE(foreign);
    std::move(mine).retire(*foreign);
    pool->poll();
    EXPECT_EQ(pool->owner_of(0), BufferOwner::quarantined);
    EXPECT_EQ(backend->requeues_of(0), 0U);
    std::move(theirs).retire(*theirs.finished(finished_on(1)));
}

// Review P2-5: dropping a pool that was never torn down still closes healthy
// exports once, and hands unresolved ones to the fault-recovery owner.
TEST_F(LeaseTest, DroppingAHealthyPoolClosesEachExportOnce) {
    { auto lease = acquire(0); }
    pool->poll();
    pool.reset();
    EXPECT_EQ(backend->closed.size(), 8U);
    EXPECT_EQ(std::set<int>(backend->closed.begin(), backend->closed.end()).size(), 8U);
}

TEST_F(LeaseTest, DroppingAPoolKeepsUnresolvedExportsOpen) {
    std::vector<int> kept;
    auto check = check_pool(*derive_layout(entry(), 1920, 1088), test::test_pool(8));
    CapturePoolConfig config;
    config.stream_id = kStream;
    config.capture_generation = kGeneration;
    CapturePool::Dependencies dependencies{backend, fences, clock.fn()};
    dependencies.keep_unresolved_exports = [&kept](std::vector<int> fds) { kept = std::move(fds); };
    pool = CapturePool::create(config, std::move(check.buffers), dependencies);
    backend->closed.clear(); // the fixture's pool closed its own exports when replaced
    auto retiring = acquire(0);
    retiring.mark_submitted(1);
    std::move(retiring).retire(fence(FenceStatus::pending));
    {
        auto dropped = acquire(1);
        dropped.mark_submitted(1);
    } // quarantined
    pool.reset();
    EXPECT_EQ(kept, (std::vector<int>{100, 101}));
    EXPECT_EQ(backend->closed.size(), 6U);
    EXPECT_EQ(std::count(backend->closed.begin(), backend->closed.end(), 100), 0);
}

TEST_F(LeaseTest, ExplicitTeardownThenDropClosesNothingTwice) {
    EXPECT_EQ(pool->shutdown(clock.now() + 1s), CapturePool::Teardown::reclaimed);
    pool.reset();
    EXPECT_EQ(backend->closed.size(), 8U);
}


TEST_F(LeaseTest, CreditCapDropsFreshOutputUnsampled) {
    auto a = acquire(0);
    auto b = acquire(1);
    a.mark_submitted(1);
    std::move(a).retire(fence(FenceStatus::pending)); // retiring still holds a credit
    auto c = acquire(2);
    EXPECT_EQ(refused(3), (Refusal{GpuRefusal::credits_exhausted, "presenter_credits"}));
    EXPECT_EQ(backend->requeues_of(3), 1U); // went straight back to the decoder
    const auto counters = pool->counters();
    EXPECT_EQ(counters.credits_exhausted, 1U);
    EXPECT_EQ(counters.dropped_unsampled, 1U);
    EXPECT_EQ(counters.leases_outstanding_max, 3U);
    std::move(b).return_unused();
    auto d = acquire(3);
    EXPECT_EQ(d.frame().identity.buffer_index, 3U);
}

TEST_F(LeaseTest, ThreeConsecutiveImportFailuresFaultTheGeneration) {
    auto lease = acquire(0);
    lease.report_import(false);
    lease.report_import(false);
    lease.report_import(true); // a success resets the run
    lease.report_import(false);
    lease.report_import(false);
    EXPECT_FALSE(pool->fault());
    lease.report_import(false);
    EXPECT_EQ(pool->fault(), (Refusal{GpuRefusal::import_failed, "consecutive_import_failures"}));
    EXPECT_EQ(pool->counters().import_failures, 5U);
    std::move(lease).return_unused();
    pool->poll();
    EXPECT_EQ(pool->owner_of(0), BufferOwner::idle); // no requeue after a fault
}

TEST_F(LeaseTest, DecoderHandingOutALeasedBufferFaults) {
    auto lease = acquire(0);
    EXPECT_EQ(refused(0), (Refusal{GpuRefusal::generation_faulted, "buffer_not_with_decoder"}));
    EXPECT_TRUE(pool->fault());
}

TEST_F(LeaseTest, OtherGenerationsAndColourChangesAreRefused) {
    auto wrong = id(0);
    wrong.capture_generation = kGeneration + 1;
    auto result = pool->acquire(wrong, ResolvedColour{});
    EXPECT_EQ(std::get<Refusal>(result), (Refusal{GpuRefusal::invalid_descriptor, "identity_mismatch"}));
    EXPECT_FALSE(pool->fault());
    { auto first = acquire(0); }
    ResolvedColour other;
    other.range = ColourRange::full;
    EXPECT_EQ(refused(1, other).code, GpuRefusal::generation_faulted);
    EXPECT_EQ(pool->fault(), (Refusal{GpuRefusal::colour_unsupported, "colour_changed"}));
}

TEST_F(LeaseTest, HealthyShutdownClosesEachDistinctFdOnce) {
    auto lease = acquire(0);
    lease.mark_submitted(1);
    auto sync = fence(FenceStatus::pending);
    const int fd = sync.get();
    std::move(lease).retire(std::move(sync));
    pool->stop_admission();
    const auto deadline = clock.now() + 1s;
    EXPECT_EQ(pool->shutdown(deadline), CapturePool::Teardown::pending);
    fences->set(fd, FenceStatus::signalled);
    EXPECT_EQ(pool->shutdown(deadline), CapturePool::Teardown::reclaimed);
    EXPECT_EQ(backend->total_requeues(), 0U); // nothing requeued once admission stopped
    EXPECT_EQ(backend->closed.size(), 8U);    // 8 buffers, one shared fd each
    EXPECT_EQ(pool->shutdown(deadline), CapturePool::Teardown::reclaimed);
    EXPECT_EQ(backend->closed.size(), 8U);
}

TEST_F(LeaseTest, ShutdownPastDeadlineOrWithQuarantineNeedsRestart) {
    auto held = acquire(0);
    const auto deadline = clock.now() + 1s;
    EXPECT_EQ(pool->shutdown(deadline), CapturePool::Teardown::pending);
    clock.advance(1s);
    EXPECT_EQ(pool->shutdown(deadline), CapturePool::Teardown::restart_required);
    EXPECT_TRUE(backend->closed.empty());
    held.mark_submitted(1);
    { auto dropped = std::move(held); }
    EXPECT_EQ(pool->shutdown(clock.now() + 1s), CapturePool::Teardown::restart_required);
    EXPECT_TRUE(backend->closed.empty()); // unsafe resources are kept
}

TEST_F(LeaseTest, MailboxSupersedesAndReturnsTheDisplacedLease) {
    LatestMailbox<FrameLease> mailbox;
    EXPECT_FALSE(mailbox.publish(acquire(0)));
    auto displaced = mailbox.publish(acquire(1));
    ASSERT_TRUE(displaced);
    std::move(*displaced).return_unused();
    pool->poll();
    EXPECT_EQ(backend->requeues_of(0), 1U);
    EXPECT_EQ(mailbox.superseded(), 1U);
    auto taken = mailbox.take();
    ASSERT_TRUE(taken);
    EXPECT_EQ(taken->frame().identity.buffer_index, 1U);
    EXPECT_FALSE(mailbox.pending());
}

TEST_F(LeaseTest, CreateRejectsIncompleteDependencies) {
    EXPECT_FALSE(CapturePool::create({}, {}, {backend, fences, clock.fn()}));
    auto check = check_pool(*derive_layout(entry(), 1920, 1088), test::test_pool(4));
    EXPECT_FALSE(CapturePool::create({}, check.buffers, {nullptr, fences, clock.fn()}));
    EXPECT_FALSE(CapturePool::create({}, check.buffers, {backend, nullptr, clock.fn()}));
}

// Decode worker and render thread race acquire/retire/poll (run under TSan).
TEST_F(LeaseTest, ConcurrentAcquireRetireAndPoll) {
    pool = make_pool(8);
    std::mutex handoff_mutex;
    std::vector<FrameLease> handoff;
    std::atomic<bool> done{false};
    std::thread render([&] {
        for (;;) {
            const bool finished = done.load();
            std::optional<FrameLease> lease;
            {
                const std::lock_guard lock{handoff_mutex};
                if (!handoff.empty()) {
                    lease.emplace(std::move(handoff.back()));
                    handoff.pop_back();
                }
            }
            if (!lease) {
                if (finished) {
                    break;
                }
                std::this_thread::yield();
                continue;
            }
            lease->mark_submitted(1);
            auto sync = SyncFd::adopt(test::make_fd());
            fences->set(sync->get(), FenceStatus::signalled);
            std::move(*lease).retire(std::move(*sync));
        }
    });
    std::uint32_t next = 0;
    for (int frame = 0; frame < 2000; ++frame) {
        pool->poll();
        for (std::uint32_t index = 0; index < 8; ++index) {
            const std::uint32_t candidate = (next + index) % 8;
            if (pool->owner_of(candidate) != BufferOwner::decoder) {
                continue;
            }
            auto result = pool->acquire(id(candidate, static_cast<std::uint64_t>(frame)), ResolvedColour{});
            if (std::holds_alternative<FrameLease>(result)) {
                const std::lock_guard lock{handoff_mutex};
                handoff.push_back(std::get<FrameLease>(std::move(result)));
            }
            next = candidate + 1;
            break;
        }
    }
    done = true;
    render.join();
    for (int round = 0; round < 4; ++round) {
        pool->poll();
    }
    EXPECT_FALSE(pool->fault());
    const auto counters = pool->counters();
    EXPECT_LE(counters.leases_outstanding_max, 3U);
    EXPECT_EQ(counters.requeues, backend->total_requeues());
    EXPECT_EQ(pool->shutdown(clock.now() + 1s), CapturePool::Teardown::reclaimed);
}

TEST(SyncFileProbe, NonSyncFilesAreNeverSignalled) {
    const auto probe = make_sync_file_probe();
    EXPECT_EQ(probe->poll(-1), FenceStatus::invalid);
    const int fd = test::make_fd();
    EXPECT_EQ(probe->poll(fd), FenceStatus::invalid); // ENOTTY on a pipe
    ::close(fd);
    EXPECT_EQ(probe->poll(fd), FenceStatus::invalid); // EBADF
}

TEST(SyncFd, AdoptsOnlyRealFdsAndClosesOnce) {
    EXPECT_FALSE(SyncFd::adopt(-1));
    const int fd = test::make_fd();
    {
        auto owned = SyncFd::adopt(fd);
        ASSERT_TRUE(owned);
        SyncFd moved{std::move(*owned)};
        EXPECT_EQ(moved.get(), fd);
        EXPECT_EQ(owned->get(), -1);
    }
    EXPECT_EQ(::fcntl(fd, F_GETFD), -1); // closed by exactly one owner
}

} // namespace
} // namespace aa::consumer::gpu
