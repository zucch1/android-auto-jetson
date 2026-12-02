// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/Supervisor.hpp>

#include <gtest/gtest.h>

namespace aa::consumer::gpu {
namespace {

using namespace std::chrono_literals;

const Clock::time_point kStart{Clock::duration{5'000'000}};

TEST(ProgressWatchdog, FiresAtTheLimitWhereProgressIsExpected) {
    ProgressWatchdog watchdog;
    EXPECT_FALSE(watchdog.check(kStart + 10s)); // nothing expected, nothing stalls
    watchdog.expect(StallKind::render_progress, kStart);
    EXPECT_FALSE(watchdog.check(kStart + 499ms));
    EXPECT_EQ(watchdog.check(kStart + 500ms), StallKind::render_progress);
    watchdog.progressed(StallKind::render_progress, kStart + 400ms);
    EXPECT_FALSE(watchdog.check(kStart + 899ms));
    watchdog.satisfied(StallKind::render_progress);
    EXPECT_FALSE(watchdog.check(kStart + 10s));
}

TEST(ProgressWatchdog, PausedOrHiddenIsNotAStallButADecoderCallStillIs) {
    ProgressWatchdog watchdog;
    watchdog.expect(StallKind::render_progress, kStart);
    watchdog.expect(StallKind::decoder_call, kStart + 100ms);
    watchdog.set_paused(true, kStart + 50ms);
    EXPECT_EQ(watchdog.check(kStart + 700ms), StallKind::decoder_call);
    watchdog.satisfied(StallKind::decoder_call);
    EXPECT_FALSE(watchdog.check(kStart + 5s));
    watchdog.set_paused(false, kStart + 5s); // resuming restarts the render clock
    EXPECT_FALSE(watchdog.check(kStart + 5s + 499ms));
    EXPECT_EQ(watchdog.check(kStart + 5s + 500ms), StallKind::render_progress);
}

// Review P2-6: hiding the renderer must not disable the detach watchdog.
TEST(ProgressWatchdog, DetachWhileHiddenStillStalls) {
    ProgressWatchdog watchdog;
    watchdog.set_paused(true, kStart);
    watchdog.expect(StallKind::detach, kStart);
    watchdog.expect(StallKind::render_progress, kStart);
    EXPECT_FALSE(watchdog.check(kStart + 499ms));
    EXPECT_EQ(watchdog.check(kStart + 500ms), StallKind::detach);
    watchdog.satisfied(StallKind::detach);
    EXPECT_FALSE(watchdog.check(kStart + 10s)); // render progress stays paused
}

TEST(ProgressWatchdog, ReportsTheOldestStallAndNamesIt) {
    ProgressWatchdog watchdog;
    watchdog.expect(StallKind::detach, kStart + 100ms);
    watchdog.expect(StallKind::fence_unsignalled, kStart);
    EXPECT_EQ(watchdog.check(kStart + 1s), StallKind::fence_unsignalled);
    EXPECT_EQ(stall_name(StallKind::fence_unsignalled), "fence_unsignalled");
    EXPECT_EQ(stall_name(StallKind::decoder_call), "decoder_call_blocked");
}

TEST(GpuPathSupervisor, FirstFaultIsIssuedOnce) {
    GpuPathSupervisor supervisor;
    ASSERT_FALSE(supervisor.admit_pool(1, 1000));
    const Refusal cause{GpuRefusal::generation_faulted, "fence_timeout"};
    EXPECT_EQ(supervisor.report_fault(1, cause), cause);
    EXPECT_FALSE(supervisor.report_fault(1, cause));
    EXPECT_FALSE(supervisor.report_fault(99, cause)); // not a live pool
    EXPECT_EQ(supervisor.faults_issued(), 1U);
    EXPECT_FALSE(supervisor.restart_required());
}

TEST(GpuPathSupervisor, SecondFaultWhileTheFirstIsUnresolvedNeedsRestart) {
    GpuPathSupervisor supervisor;
    ASSERT_FALSE(supervisor.admit_pool(1, 1000));
    ASSERT_TRUE(supervisor.report_fault(1, Refusal{GpuRefusal::generation_faulted, "lease_dropped_unfenced"}));
    ASSERT_FALSE(supervisor.admit_pool(2, 1000)); // replacement within budget
    const auto second = supervisor.report_fault(2, Refusal{GpuRefusal::import_failed, "consecutive_import_failures"});
    EXPECT_EQ(second, (Refusal{GpuRefusal::restart_required, "second_fault:consecutive_import_failures"}));
    EXPECT_TRUE(supervisor.restart_required());
    EXPECT_EQ(supervisor.admit_pool(3, 1000), (Refusal{GpuRefusal::restart_required, "restart_pending"}));
}

TEST(GpuPathSupervisor, ResolvedFaultsDoNotAccumulate) {
    GpuPathSupervisor supervisor;
    ASSERT_FALSE(supervisor.admit_pool(1, 1000));
    ASSERT_TRUE(supervisor.report_fault(1, Refusal{GpuRefusal::generation_faulted, "x"}));
    supervisor.pool_reclaimed(1);
    ASSERT_FALSE(supervisor.admit_pool(2, 1000));
    const Refusal cause{GpuRefusal::generation_faulted, "y"};
    EXPECT_EQ(supervisor.report_fault(2, cause), cause);
    EXPECT_FALSE(supervisor.restart_required());
}

TEST(GpuPathSupervisor, ReplacementOnlyWithinBudget) {
    GpuPathSupervisor supervisor{GpuPathSupervisor::Budget{2, 3000}};
    ASSERT_FALSE(supervisor.admit_pool(1, 1000));
    EXPECT_EQ(supervisor.admit_pool(1, 1000), (Refusal{GpuRefusal::generation_faulted, "generation_reused"}));
    EXPECT_EQ(supervisor.admit_pool(2, 2001), (Refusal{GpuRefusal::restart_required, "live_byte_budget"}));
    ASSERT_FALSE(supervisor.admit_pool(2, 2000));
    EXPECT_EQ(supervisor.admit_pool(3, 1), (Refusal{GpuRefusal::restart_required, "live_pool_budget"}));
    EXPECT_EQ(supervisor.live_pools(), 2U);
}

TEST(GpuPathSupervisor, OverdueTeardownNeedsRestart) {
    GpuPathSupervisor supervisor;
    supervisor.teardown_overdue();
    EXPECT_TRUE(supervisor.restart_required());
    EXPECT_EQ(supervisor.admit_pool(1, 1)->code, GpuRefusal::restart_required);
}

} // namespace
} // namespace aa::consumer::gpu
