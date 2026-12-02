// SPDX-License-Identifier: GPL-3.0-or-later
// #85 PR 7 (docs/gpu-video.md §12): the consumer's one-slot presentation
// accounting. Schedules, discontinuities, late bursts and smoothness are fed
// in time order on a fake clock; the replay drives the real #256 content clock
// with the A26 Wi-Fi capture.
#include <aa/display/PresentationPacing.hpp>

#include "VideoContentClock.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <optional>
#include <vector>

namespace {

using aa::display::PresentationPacing;
using Cause = PresentationPacing::Cause;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kRefresh = PresentationPacing::kDefaultRefreshNs;

// A frame offered to the presenter: its content timestamp and when it entered
// the mailbox (after release, socket and decode).
struct Offer final {
    std::int64_t scheduled;
    std::int64_t at;
    std::int64_t phone_ns{}; // replay only: the phone's own time for the frame
};

struct Played final {
    std::vector<PresentationPacing::Superseded> superseded{};
    std::vector<PresentationPacing::Presented> presented{};
    std::vector<std::int64_t> drawn_at{}; // pass times that drew a new frame
};

// Offers and vsync passes merged in time order; an offer and a pass at the
// same instant: the offer first. Passes run from the first offer to 100 ms
// after the last, with the given phase, skipping any stall interval.
Played play(PresentationPacing& pacing, const std::vector<Offer>& offers, std::int64_t phase = 0,
         std::optional<std::pair<std::int64_t, std::int64_t>> stall = std::nullopt) {
    Played run;
    if (offers.empty()) { return run; }
    const std::int64_t refresh = pacing.refresh_ns();
    std::int64_t vsync = offers.front().at - (offers.front().at % refresh) + phase;
    const std::int64_t end = offers.back().at + 100 * kMs;
    std::size_t next = 0;
    std::uint64_t id = 0;
    while (next < offers.size() || vsync <= end) {
        if (next < offers.size() && (vsync > end || offers[next].at <= vsync)) {
            if (auto replaced = pacing.offer(++id, offers[next].scheduled, offers[next].at)) {
                run.superseded.push_back(*replaced);
            }
            ++next;
            continue;
        }
        if (!stall || vsync < stall->first || vsync >= stall->second) {
            if (auto drawn = pacing.pass(vsync)) {
                run.presented.push_back(*drawn);
                run.drawn_at.push_back(vsync);
            }
        }
        vsync += refresh;
    }
    return run;
}

std::size_t count(const Played& run, Cause cause) {
    return static_cast<std::size_t>(std::count_if(run.superseded.begin(), run.superseded.end(),
                                                  [cause](const auto& s) { return s.cause == cause; }));
}

std::size_t late(const Played& run) {
    return static_cast<std::size_t>(
        std::count_if(run.presented.begin(), run.presented.end(), [](const auto& p) { return p.late; }));
}

// A steady feed: content time t, offered at t + delay.
std::vector<Offer> steady(std::int64_t from, std::int64_t step, int frames, std::int64_t delay) {
    std::vector<Offer> out;
    for (int i = 0; i < frames; ++i) {
        const std::int64_t t = from + i * step;
        out.push_back({t, t + delay});
    }
    return out;
}

constexpr std::int64_t kT0 = 10'000 * kMs;
constexpr std::int64_t kHold = 120 * kMs;

TEST(PresentationPacing, OnTimeFeedIsDrawnOnceEachAndNeverLate) {
    PresentationPacing pacing;
    const Played run = play(pacing, steady(kT0, 33'333'333, 300, kHold), 5 * kMs);
    EXPECT_TRUE(run.superseded.empty());
    EXPECT_EQ(run.presented.size(), 300U);
    EXPECT_EQ(late(run), 0U);
    EXPECT_EQ(pacing.stats().rebases, 0U);
    EXPECT_EQ(pacing.stats().restarts, 0U);
}

TEST(PresentationPacing, SixtyOnSixtyWithJitterAcrossTheVsyncIsAPhaseCollision) {
    // Frames 16.7 ms apart whose release jitters by +-3 ms around a vsync: two
    // can land between the same two passes although both are on schedule.
    PresentationPacing pacing;
    std::vector<Offer> offers = steady(kT0, kRefresh, 600, kHold);
    for (std::size_t i = 0; i < offers.size(); ++i) { offers[i].at += (i % 2 == 0 ? -3 : 3) * kMs; }
    const Played run = play(pacing, offers, (kT0 + kHold) % kRefresh);
    ASSERT_FALSE(run.superseded.empty());
    EXPECT_EQ(count(run, Cause::phase_collision), run.superseded.size());
    EXPECT_EQ(pacing.stats().phase_collision, run.superseded.size());
    EXPECT_EQ(run.presented.size() + run.superseded.size(), offers.size());
}

TEST(PresentationPacing, TwoFramesScheduledInOneRefreshAreASourceBurst) {
    PresentationPacing pacing;
    std::vector<Offer> offers = steady(kT0, 33'333'333, 30, kHold);
    // A frame scheduled 4 ms after the one before it (both on time).
    offers.insert(offers.begin() + 16, Offer{offers[15].scheduled + 4 * kMs, offers[15].at + 4 * kMs});
    const Played run = play(pacing, offers, 15 * kMs);
    ASSERT_EQ(run.superseded.size(), 1U);
    EXPECT_EQ(run.superseded[0].cause, Cause::source_burst);
    EXPECT_EQ(run.superseded[0].frame, 16U);
    EXPECT_EQ(late(run), 0U);
}

TEST(PresentationPacing, NoPassForMoreThanARefreshIsAPresenterStall) {
    PresentationPacing pacing;
    const auto offers = steady(kT0, kRefresh, 120, kHold);
    const std::int64_t from = offers[40].at + 1;
    const Played run = play(pacing, offers, kRefresh / 2, std::make_pair(from, from + 100 * kMs));
    ASSERT_GE(run.superseded.size(), 4U);
    // Frames are 1 refresh apart: the first loss is not yet a stall.
    EXPECT_EQ(count(run, Cause::presenter_stall), run.superseded.size() - 1);
    EXPECT_EQ(count(run, Cause::phase_collision), 1U);
    // The pass after the stall draws the newest frame, which is on time.
    EXPECT_EQ(late(run), 0U);
}

TEST(PresentationPacing, WithheldVideoDeliveredTogetherStaysLate) {
    // #259: 1 s of a 60 fps feed withheld, then released at once and decoded
    // 11 ms apart: close to the cadence, but the backlog drains 5.7 ms a
    // frame, so it is not a schedule move. (Past 2 s the receiver re-anchors
    // its content clock itself; a late period longer than the 4 s window
    // becomes the baseline, as in the receiver's envelope.)
    PresentationPacing pacing;
    std::vector<Offer> offers = steady(kT0, kRefresh, 120, kHold);
    const std::int64_t gap_from = offers.back().scheduled + kRefresh;
    const std::int64_t released = gap_from + kHold + 1'000 * kMs;
    for (int i = 0; i < 300; ++i) {
        const std::int64_t t = gap_from + i * kRefresh;
        offers.push_back({t, std::max(t + kHold, released + i * 11 * kMs)});
    }
    const Played run = play(pacing, offers, kRefresh / 3);
    EXPECT_EQ(pacing.stats().rebases, 0U);
    EXPECT_EQ(pacing.stats().restarts, 0U);
    EXPECT_GT(count(run, Cause::late), 40U);
    EXPECT_EQ(count(run, Cause::presenter_stall), 0U);
    EXPECT_LE(count(run, Cause::phase_collision), 3U);
    EXPECT_GT(late(run), 50U);
    EXPECT_GT(pacing.stats().late_max_ns, 950 * kMs);
    // Lateness drains as the backlog is caught up; the newest frame is on time.
    ASSERT_FALSE(run.presented.empty());
    EXPECT_FALSE(run.presented.back().late);
}

TEST(PresentationPacing, ScheduleThatMovesLaterIsFollowedAfterHalfASecond) {
    // The hold rises by 80 ms (audio offset up): the cadence is kept, so it is
    // a schedule move. At most ~half a second of frames counts as late.
    PresentationPacing pacing;
    std::vector<Offer> offers = steady(kT0, 33'333'333, 150, kHold);
    const auto later = steady(offers.back().scheduled + 33'333'333, 33'333'333, 150, kHold + 80 * kMs);
    offers.insert(offers.end(), later.begin(), later.end());
    const Played run = play(pacing, offers, 7 * kMs);
    EXPECT_EQ(pacing.stats().rebases, 1U);
    EXPECT_TRUE(run.superseded.empty());
    EXPECT_GE(late(run), 8U);
    EXPECT_LE(late(run), 17U);
    EXPECT_FALSE(run.presented.back().late);
}

TEST(PresentationPacing, ClockDiscontinuities) {
    // Earlier schedule (re-anchored content clock, shorter hold): followed at once.
    {
        PresentationPacing pacing;
        std::vector<Offer> offers = steady(kT0, 33'333'333, 90, kHold);
        const auto next = steady(offers.back().scheduled + 450 * kMs, 33'333'333, 90, kHold - 60 * kMs);
        offers.insert(offers.end(), next.begin(), next.end());
        const Played run = play(pacing, offers, 9 * kMs);
        EXPECT_EQ(late(run), 0U);
        EXPECT_TRUE(run.superseded.empty());
        EXPECT_EQ(pacing.stats().restarts, 0U);
    }
    // A timestamp that goes back (a new session): the schedule restarts.
    {
        PresentationPacing pacing;
        std::vector<Offer> offers = steady(kT0, 33'333'333, 90, kHold);
        const std::int64_t resume = offers.back().at + 200 * kMs;
        for (int i = 0; i < 90; ++i) {
            const std::int64_t t = kT0 - 5'000 * kMs + i * std::int64_t{33'333'333};
            offers.push_back({t, resume + i * std::int64_t{33'333'333}});
        }
        const Played run = play(pacing, offers, 9 * kMs);
        EXPECT_EQ(pacing.stats().restarts, 1U);
        EXPECT_EQ(late(run), 0U);
        EXPECT_TRUE(run.superseded.empty());
    }
    // reset() (stream ended) forgets the pending frame and the schedule.
    {
        PresentationPacing pacing;
        EXPECT_FALSE(pacing.offer(1, kT0, kT0 + kHold));
        pacing.reset();
        EXPECT_FALSE(pacing.offer(2, kT0 - 1'000 * kMs, kT0 + kHold + 1 * kMs));
        EXPECT_EQ(pacing.stats().restarts, 0U);
        const auto drawn = pacing.pass(kT0 + kHold + 2 * kMs);
        ASSERT_TRUE(drawn);
        EXPECT_EQ(drawn->frame, 2U);
        EXPECT_FALSE(drawn->late);
    }
}

TEST(PresentationPacing, SummaryIsRateLimitedAndCarriesCauses) {
    PresentationPacing pacing;
    EXPECT_FALSE(pacing.take_summary(kT0));
    EXPECT_FALSE(pacing.offer(1, kT0, kT0 + kHold));
    const auto replaced = pacing.offer(2, kT0 + 1 * kMs, kT0 + kHold + 1 * kMs);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(PresentationPacing::superseded_json(*replaced),
              "{\"event\":\"video_superseded\",\"frame\":1,\"by_frame\":2,\"scheduled_ns\":10000000000,"
              "\"deadline_ns\":10120000000,\"offered_ns\":10120000000,\"replaced_ns\":10121000000,"
              "\"cause\":\"source_burst\"}\n");
    EXPECT_FALSE(pacing.take_summary(kT0 + kHold + 2 * kMs)); // anchors the interval
    EXPECT_FALSE(pacing.take_summary(kT0 + kHold + 900 * kMs));
    const auto summary = pacing.take_summary(kT0 + kHold + 1'002 * kMs);
    ASSERT_TRUE(summary);
    EXPECT_EQ(*summary,
              "{\"event\":\"video_pacing\",\"refresh_ns\":16666667,\"offered\":2,\"presented\":0,"
              "\"superseded\":1,\"superseded_presenter_stall\":0,\"superseded_late\":0,"
              "\"superseded_source_burst\":1,\"superseded_phase_collision\":0,\"late\":0,"
              "\"late_max_ms\":0.0,\"rebases\":0,\"restarts\":0}\n");
    // Nothing offered since: no new summary.
    EXPECT_FALSE(pacing.take_summary(kT0 + kHold + 3'000 * kMs));
}

// ---- Schedule replay: the A26 Wi-Fi capture through the #256 content clock.

struct CaptureRow final {
    int role;
    std::int64_t phone_step_us;
    std::int64_t arrival_step_us;
};
constexpr CaptureRow kA26WifiCapture[] = {
#include "a26_wifi_pts.inc"
};

// The receiver's release, simplified from VideoOutlet: a frame leaves at its
// stamp + hold, never before it arrived, never more than the cap after it
// arrived, and in order. It reaches the mailbox after a socket + decode time,
// decoded one at a time. An optional drought withholds the video arriving in
// [from, from + length) until its end, as #256's injected droughts did.
struct Drought final {
    std::int64_t from;
    std::int64_t length;
};

std::vector<Offer> replay_capture(bool phone_pacing, std::optional<Drought> drought = std::nullopt) {
    constexpr std::int64_t kHoldNs = 200 * kMs;
    constexpr std::int64_t kCap = 400 * kMs;
    constexpr std::int64_t kDecode = 6 * kMs;
    constexpr std::int64_t kDecodeEach = 2 * kMs;
    aa::wired_receiver::VideoContentClock clock;
    std::vector<Offer> offers;
    std::int64_t arrival = kT0;
    std::uint64_t phone_us = 1'000'000;
    std::int64_t last_release = 0;
    std::int64_t last_stamp = 0;
    std::int64_t last_offered = 0;
    for (const auto& row : kA26WifiCapture) {
        // Both steps are from the previous row, of either role.
        arrival += row.arrival_step_us * 1'000;
        phone_us = static_cast<std::uint64_t>(static_cast<std::int64_t>(phone_us) + row.phone_step_us);
        if (row.role != 0) { continue; }
        std::int64_t arrived = arrival;
        if (drought && arrived >= kT0 + drought->from && arrived < kT0 + drought->from + drought->length) {
            arrived = kT0 + drought->from + drought->length;
        }
        std::int64_t stamp = phone_pacing ? clock.map(phone_us, arrived) : arrived;
        stamp = std::max(stamp, last_stamp + 1);
        last_stamp = stamp;
        const std::int64_t release =
            std::max(last_release, std::min(arrived + kCap, std::max(arrived, stamp + kHoldNs)));
        last_release = release;
        last_offered = std::max(release + kDecode, last_offered + kDecodeEach);
        offers.push_back({stamp, last_offered, static_cast<std::int64_t>(phone_us) * 1'000});
    }
    return offers;
}

// How far each drawn frame's spacing differs from the phone's spacing of the
// same frames, after the first 10 s (as #256's table): the phone's own pauses
// are not unsmoothness, frames shown together or held back are.
struct Smoothness final {
    std::size_t off_by_50ms{};
    std::int64_t p99{};
};

Smoothness smoothness(const Played& run, const std::vector<Offer>& offers) {
    std::vector<std::int64_t> off;
    for (std::size_t i = 1; i < run.drawn_at.size(); ++i) {
        if (run.drawn_at[i - 1] < kT0 + 10'000 * kMs) { continue; }
        const std::int64_t drawn = run.drawn_at[i] - run.drawn_at[i - 1];
        const std::int64_t scheduled =
            offers[run.presented[i].frame - 1].phone_ns - offers[run.presented[i - 1].frame - 1].phone_ns;
        off.push_back(std::llabs(drawn - scheduled));
    }
    std::sort(off.begin(), off.end());
    Smoothness out;
    out.off_by_50ms = static_cast<std::size_t>(
        std::count_if(off.begin(), off.end(), [](std::int64_t value) { return value > 50 * kMs; }));
    out.p99 = off.empty() ? 0 : off[off.size() * 99 / 100];
    return out;
}

TEST(PresentationPacingReplay, PhonePacingIsSmoothAndItsSupersessionsAreNotSourceBursts) {
    PresentationPacing phone_pacing;
    const auto phone_offers = replay_capture(true);
    const Played phone = play(phone_pacing, phone_offers, 4 * kMs);
    PresentationPacing arrival_pacing;
    const auto arrival_offers = replay_capture(false);
    const Played arrival = play(arrival_pacing, arrival_offers, 4 * kMs);

    ASSERT_EQ(phone_offers.size(), arrival_offers.size());
    ASSERT_GT(phone_offers.size(), 2'000U);
    // Every frame is drawn or superseded with a cause (§11's disposition).
    EXPECT_EQ(phone.presented.size() + phone.superseded.size(), phone_offers.size());
    EXPECT_EQ(arrival.presented.size() + arrival.superseded.size(), arrival_offers.size());

    // Arrival stamps hide the bunches from the schedule: they show up as
    // frames scheduled into one refresh (325 of 390 at the time of writing).
    EXPECT_GT(count(arrival, Cause::source_burst), 250U);
    EXPECT_EQ(count(arrival, Cause::presenter_stall), 0U);
    // Content stamps space them (1 left).
    EXPECT_LE(phone.superseded.size(), 5U);
    EXPECT_EQ(count(phone, Cause::source_burst), 0U);
    EXPECT_EQ(count(phone, Cause::presenter_stall), 0U);
    EXPECT_EQ(phone_pacing.stats().restarts, 0U);

    // Smoothness: p99 8.4 ms against 116.6 ms, 1 against 229 frames off by
    // more than 50 ms.
    const Smoothness phone_smooth = smoothness(phone, phone_offers);
    const Smoothness arrival_smooth = smoothness(arrival, arrival_offers);
    EXPECT_LE(phone_smooth.p99, kRefresh);
    EXPECT_LE(phone_smooth.off_by_50ms, 3U);
    EXPECT_GT(arrival_smooth.p99, 100 * kMs);
    EXPECT_GT(arrival_smooth.off_by_50ms, 150U);
}

TEST(PresentationPacingReplay, DroughtIsShownLateAndNotTakenForAScheduleMove) {
    // 600 ms of video withheld 30 s into the capture, then delivered at once.
    PresentationPacing pacing;
    const auto offers = replay_capture(true, Drought{30'000 * kMs, 600 * kMs});
    const Played run = play(pacing, offers, 4 * kMs);
    EXPECT_EQ(run.presented.size() + run.superseded.size(), offers.size());
    EXPECT_EQ(pacing.stats().rebases, 0U);
    EXPECT_EQ(count(run, Cause::presenter_stall), 0U);
    // The backlog arrives together: what the presenter skips is late, not a
    // burst of the schedule or a vsync collision.
    EXPECT_GE(count(run, Cause::late), 5U);
    EXPECT_EQ(count(run, Cause::late), run.superseded.size() - count(run, Cause::phase_collision));
    EXPECT_LE(count(run, Cause::phase_collision), 2U);
    EXPECT_GE(pacing.stats().late, 1U);
    EXPECT_GT(pacing.stats().late_max_ns, 150 * kMs);
    // And it is over: the last second is on time.
    for (std::size_t i = 0; i < run.presented.size(); ++i) {
        if (run.drawn_at[i] > run.drawn_at.back() - 1'000 * kMs) { EXPECT_FALSE(run.presented[i].late) << i; }
    }
}

} // namespace
