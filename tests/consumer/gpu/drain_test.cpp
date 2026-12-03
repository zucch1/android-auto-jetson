// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/Drain.hpp>

#include <gtest/gtest.h>

namespace aa::consumer::gpu {
namespace {

using namespace std::chrono_literals;
const std::chrono::steady_clock::time_point kStart{std::chrono::seconds{100}};

TEST(Drain, WithoutLastNeedsTheExactSetEveryOutputAndQuiet) {
    DrainTracker drain{{10, 11}, 2, 100ms, kStart};
    EXPECT_FALSE(drain.picture(10, false, kStart + 1ms));
    EXPECT_FALSE(drain.output_returned(kStart + 2ms));
    EXPECT_FALSE(drain.output_returned(kStart + 3ms));
    EXPECT_EQ(drain.complete(kStart + 10s), DrainBasis::none); // picture 11 missing
    EXPECT_FALSE(drain.picture(11, false, kStart + 20ms));
    EXPECT_EQ(drain.complete(kStart + 119ms), DrainBasis::none);
    EXPECT_EQ(drain.complete(kStart + 120ms), DrainBasis::all_pictures_then_idle_without_last);
    EXPECT_EQ(drain.longest_gap(), 17ms);
}

TEST(Drain, LateEventsRestartTheQuietPeriod) {
    DrainTracker drain{{10}, 1, 100ms, kStart};
    EXPECT_FALSE(drain.picture(10, false, kStart + 1ms));
    EXPECT_FALSE(drain.output_returned(kStart + 50ms));
    drain.eos_event(kStart + 90ms);
    EXPECT_EQ(drain.complete(kStart + 189ms), DrainBasis::none);
    EXPECT_FALSE(drain.empty_capture(false, kStart + 189ms));
    EXPECT_EQ(drain.complete(kStart + 288ms), DrainBasis::none);
    EXPECT_EQ(drain.complete(kStart + 289ms), DrainBasis::all_pictures_then_idle_without_last);
}

TEST(Drain, EosAloneNeverCompletes) {
    DrainTracker drain{{10}, 0, 100ms, kStart};
    drain.eos_event(kStart);
    EXPECT_TRUE(drain.eos_seen());
    EXPECT_EQ(drain.complete(kStart + 1h), DrainBasis::none);
}

TEST(Drain, LastIsPreferredAndNeedsOnlyTheOutputs) {
    DrainTracker drain{{10, 11}, 1, 100ms, kStart};
    EXPECT_FALSE(drain.picture(10, true, kStart));
    EXPECT_EQ(drain.complete(kStart), DrainBasis::none);
    EXPECT_FALSE(drain.output_returned(kStart));
    // LAST ends the drain; a missing picture is the caller's loss to count.
    EXPECT_EQ(drain.complete(kStart), DrainBasis::last_flag);
    EXPECT_FALSE(drain.all_pictures());
    EXPECT_EQ(drain.picture(11, false, kStart), "sequence_violation");
    EXPECT_EQ(drain.empty_capture(false, kStart), "sequence_violation");
}

TEST(Drain, UnknownRepeatedAndExtraEventsAreViolations) {
    DrainTracker drain{{10}, 1, 100ms, kStart};
    EXPECT_EQ(drain.picture(std::nullopt, false, kStart), "unexpected_picture");
    EXPECT_EQ(drain.picture(12, false, kStart), "unexpected_picture");
    EXPECT_FALSE(drain.picture(10, false, kStart));
    EXPECT_EQ(drain.picture(10, false, kStart), "unexpected_picture");
    EXPECT_FALSE(drain.output_returned(kStart));
    EXPECT_EQ(drain.output_returned(kStart), "sequence_violation");
}

TEST(Drain, Names) {
    EXPECT_EQ(drain_basis_name(DrainBasis::last_flag), "v4l2_buf_flag_last");
    EXPECT_EQ(drain_basis_name(DrainBasis::all_pictures_then_idle_without_last),
              "all_expected_pictures_then_idle_without_last");
}

} // namespace
} // namespace aa::consumer::gpu
