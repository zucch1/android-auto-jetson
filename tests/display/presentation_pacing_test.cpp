// SPDX-License-Identifier: GPL-3.0-or-later
// #85 PR 7 (docs/gpu-video.md §12): the presenter's one-slot record of what it
// did with each frame, the droppable telemetry lane it writes to, and a replay
// of the A26 Wi-Fi capture through the real #256 content clock. Lateness and
// causes are judged by tools/perf/aa_video_pacing.py (tests/perf).
#include <aa/display/PresentationPacing.hpp>
#include <aa/display/TelemetryWriter.hpp>

#include "VideoContentClock.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using aa::display::PresentationPacing;
using aa::display::TelemetryWriter;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kRefresh = 16'666'667;
constexpr std::int64_t kT0 = 10'000 * kMs;

TEST(PresentationPacing, EveryOfferEndsPresentedSupersededOrDiscarded) {
    PresentationPacing pacing;
    pacing.set_refresh_ns(kRefresh);
    EXPECT_FALSE(pacing.begin_stream(1, kT0));
    EXPECT_FALSE(pacing.offer(1, 100, kT0 + 1 * kMs));
    const auto replaced = pacing.offer(2, 200, kT0 + 3 * kMs);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(replaced->frame, 1U);
    EXPECT_EQ(replaced->timestamp_ns, 100U);
    EXPECT_EQ(replaced->by_frame, 2U);
    EXPECT_EQ(replaced->by_timestamp_ns, 200U);
    EXPECT_EQ(replaced->offered_ns, kT0 + 1 * kMs);
    EXPECT_EQ(replaced->lost_ns, kT0 + 3 * kMs);
    EXPECT_EQ(replaced->owed_since_ns, kT0 + 1 * kMs);
    EXPECT_FALSE(replaced->last_pass_ns); // no pass yet in this stream
    EXPECT_EQ(replaced->refresh_ns, kRefresh);
    EXPECT_EQ(replaced->generation, 1U);

    // A third frame before any pass: still owed since the first.
    const auto again = pacing.offer(3, 300, kT0 + 5 * kMs);
    ASSERT_TRUE(again);
    EXPECT_EQ(again->owed_since_ns, kT0 + 1 * kMs);

    EXPECT_TRUE(pacing.pass(kT0 + 16 * kMs));
    EXPECT_FALSE(pacing.pass(kT0 + 33 * kMs)); // a redraw presents nothing new
    EXPECT_FALSE(pacing.offer(4, 400, kT0 + 40 * kMs));
    const auto replaced_after_pass = pacing.offer(5, 500, kT0 + 45 * kMs);
    ASSERT_TRUE(replaced_after_pass);
    EXPECT_EQ(replaced_after_pass->last_pass_ns, kT0 + 16 * kMs);
    EXPECT_EQ(replaced_after_pass->owed_since_ns, kT0 + 40 * kMs);

    // Stop before paint: the pending frame gets its terminal disposition.
    const auto discarded = pacing.end_stream(kT0 + 50 * kMs);
    ASSERT_TRUE(discarded);
    EXPECT_EQ(discarded->frame, 5U);
    EXPECT_EQ(discarded->disposition, PresentationPacing::Disposition::stream_end);
    EXPECT_FALSE(discarded->by_frame);
    EXPECT_FALSE(pacing.end_stream(kT0 + 51 * kMs));
    EXPECT_FALSE(pacing.pass(kT0 + 60 * kMs));

    const auto& stats = pacing.stats();
    EXPECT_EQ(stats.offered, 5U);
    EXPECT_EQ(stats.presented + stats.superseded + stats.stream_end, stats.offered);
}

TEST(PresentationPacing, NewStreamDiscardsThePendingFrameAndForgetsThePresenterPhase) {
    // An in-place decoder reopen with increasing timestamps is still a new
    // generation: the old frame is discarded, not superseded by the new one.
    PresentationPacing pacing;
    static_cast<void>(pacing.begin_stream(1, kT0));
    EXPECT_FALSE(pacing.offer(1, 100, kT0));
    EXPECT_TRUE(pacing.pass(kT0 + 10 * kMs));
    EXPECT_FALSE(pacing.offer(2, 200, kT0 + 20 * kMs));
    const auto discarded = pacing.begin_stream(2, kT0 + 25 * kMs);
    ASSERT_TRUE(discarded);
    EXPECT_EQ(discarded->frame, 2U);
    EXPECT_EQ(discarded->generation, 1U);
    EXPECT_EQ(PresentationPacing::lost_json(*discarded).rfind("{\"event\":\"video_stream_discarded\"", 0), 0U);
    EXPECT_EQ(pacing.generation(), 2U);
    EXPECT_FALSE(pacing.offer(3, 300, kT0 + 30 * kMs));
    const auto replaced = pacing.offer(4, 400, kT0 + 31 * kMs);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(replaced->generation, 2U);
    EXPECT_FALSE(replaced->last_pass_ns); // the old stream's pass does not count
}

TEST(PresentationPacing, UnknownRefreshIsReportedAsUnknown) {
    PresentationPacing pacing;
    EXPECT_FALSE(pacing.refresh_ns());
    pacing.set_refresh_ns(kRefresh);
    EXPECT_EQ(pacing.refresh_ns(), kRefresh);
    pacing.set_refresh_ns(std::nullopt); // e.g. moved to a screen with no rate
    EXPECT_FALSE(pacing.refresh_ns());
    pacing.set_refresh_ns(0);
    EXPECT_FALSE(pacing.refresh_ns());
    EXPECT_FALSE(pacing.offer(1, 100, kT0));
    const auto replaced = pacing.offer(2, 200, kT0 + kMs);
    ASSERT_TRUE(replaced);
    EXPECT_NE(PresentationPacing::lost_json(*replaced).find("\"refresh_ns\":null"), std::string::npos);
}

TEST(PresentationPacing, TimestampsAreCarriedUnchangedOverTheWholeUnsignedRange) {
    // No conversion, no arithmetic: 2^63 and above stay exact (UBSan-clean).
    PresentationPacing pacing;
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    constexpr std::uint64_t kHigh = std::uint64_t{1} << 63;
    EXPECT_FALSE(pacing.offer(1, kHigh, kT0));
    const auto replaced = pacing.offer(2, kMax, kT0 + kMs);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(replaced->timestamp_ns, kHigh);
    EXPECT_EQ(replaced->by_timestamp_ns, kMax);
    const auto json = PresentationPacing::lost_json(*replaced);
    EXPECT_NE(json.find("\"timestamp_ns\":9223372036854775808,"), std::string::npos) << json;
    EXPECT_NE(json.find("\"by_timestamp_ns\":18446744073709551615,"), std::string::npos) << json;
}

TEST(PresentationPacing, RecordsAndSummary) {
    PresentationPacing pacing;
    pacing.set_refresh_ns(kRefresh);
    static_cast<void>(pacing.begin_stream(3, kT0));
    EXPECT_FALSE(pacing.take_summary(kT0, 0));
    EXPECT_FALSE(pacing.offer(1, 100, kT0 + kMs));
    const auto replaced = pacing.offer(2, 200, kT0 + 2 * kMs);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(PresentationPacing::lost_json(*replaced),
              "{\"event\":\"video_superseded\",\"frame\":1,\"timestamp_ns\":100,\"generation\":3,"
              "\"offered_ns\":10001000000,\"lost_ns\":10002000000,\"by_frame\":2,\"by_timestamp_ns\":200,"
              "\"owed_since_ns\":10001000000,\"last_pass_ns\":null,\"refresh_ns\":16666667}\n");
    EXPECT_FALSE(pacing.take_summary(kT0 + 3 * kMs, 0)); // anchors the interval
    EXPECT_TRUE(pacing.pass(kT0 + 16 * kMs));
    EXPECT_FALSE(pacing.take_summary(kT0 + 900 * kMs, 0));
    const auto summary = pacing.take_summary(kT0 + 1'004 * kMs, 7);
    ASSERT_TRUE(summary);
    EXPECT_EQ(*summary,
              "{\"event\":\"video_pacing\",\"generation\":3,\"refresh_ns\":16666667,\"offered\":2,"
              "\"presented\":1,\"superseded\":1,\"stream_end\":0,\"records_dropped\":7}\n");
    EXPECT_FALSE(pacing.take_summary(kT0 + 3'000 * kMs, 7)); // nothing offered since
}

// ---- The writer's droppable lane (finding: pacing must never displace
// qualification records, and is never written on the GUI thread).

TEST(TelemetryWriterDroppable, BurstOnASlowSinkNeverDisplacesMainRecords) {
    std::mutex mutex;
    std::vector<std::string> written;
    std::atomic<bool> slow{true};
    TelemetryWriter writer(
        [&](const std::string& line) {
            if (slow.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
            std::lock_guard lock(mutex);
            written.push_back(line);
            return true;
        },
        /*capacity=*/8, /*droppable_capacity=*/4);
    writer.set_completion_record("{\"event\":\"telemetry_complete\"}");
    // A 60 fps supersession burst far beyond the lane, interleaved with the
    // legacy records the main queue must keep.
    std::size_t accepted_droppable = 0;
    for (int i = 0; i < 200; ++i) {
        if (writer.enqueue_droppable("{\"event\":\"video_superseded\",\"frame\":" + std::to_string(i) + "}")) {
            ++accepted_droppable;
        }
        if (i % 40 == 0) {
            ASSERT_TRUE(writer.enqueue("{\"event\":\"video_presented\",\"frame\":" + std::to_string(i) + "}"));
            ASSERT_TRUE(writer.drain(std::chrono::seconds{2}));
        }
    }
    slow.store(false);
    EXPECT_TRUE(writer.close(std::chrono::seconds{5}));
    EXPECT_FALSE(writer.failed());
    EXPECT_EQ(writer.undelivered(), 0U);
    EXPECT_GT(writer.droppable_dropped(), 0U);
    EXPECT_EQ(accepted_droppable + writer.droppable_dropped(), 200U);

    std::lock_guard lock(mutex);
    std::size_t presented = 0;
    for (const auto& line : written) { presented += line.find("video_presented") != std::string::npos; }
    EXPECT_EQ(presented, 5U);
    ASSERT_GE(written.size(), 2U);
    EXPECT_EQ(written[written.size() - 2],
              "{\"event\":\"telemetry_droppable_dropped\",\"dropped\":" +
                  std::to_string(writer.droppable_dropped()) + "}\n");
    EXPECT_EQ(written.back(), "{\"event\":\"telemetry_complete\"}\n");
}

TEST(TelemetryWriterDroppable, ClosedOrFailedWriterDropsAndCounts) {
    TelemetryWriter writer([](const std::string&) { return true; });
    EXPECT_TRUE(writer.close());
    EXPECT_FALSE(writer.enqueue_droppable("{\"event\":\"video_pacing\"}"));
    EXPECT_EQ(writer.droppable_dropped(), 1U);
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

struct Frame final {
    std::uint64_t stamp;
    std::int64_t slot;     // the receiver's scheduled release
    std::int64_t offered;  // entered the presenter's mailbox
    std::int64_t phone_ns; // the phone's own time
};

// The receiver's release, simplified from VideoOutlet: stamp + hold, never
// before arrival, never more than the cap after it, in order; then socket and
// decode, one frame at a time.
std::vector<Frame> replay_capture(bool phone_pacing) {
    constexpr std::int64_t kHold = 200 * kMs;
    constexpr std::int64_t kCap = 400 * kMs;
    aa::wired_receiver::VideoContentClock clock;
    std::vector<Frame> frames;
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
        std::int64_t stamp = phone_pacing ? clock.map(phone_us, arrival) : arrival;
        stamp = std::max(stamp, last_stamp + 1);
        last_stamp = stamp;
        const std::int64_t slot = stamp + kHold;
        last_release = std::max(last_release, std::min(arrival + kCap, std::max(arrival, slot)));
        last_offered = std::max(last_release + 6 * kMs, last_offered + 2 * kMs);
        frames.push_back({static_cast<std::uint64_t>(stamp), slot, last_offered,
                          static_cast<std::int64_t>(phone_us) * 1'000});
    }
    return frames;
}

struct Played final {
    std::vector<PresentationPacing::Lost> lost{};
    std::vector<std::pair<std::size_t, std::int64_t>> drawn{}; // frame index, pass time
    PresentationPacing::Stats stats{};
};

// The recorder driven at 60 Hz passes, offers first at the same instant.
Played play(const std::vector<Frame>& frames, std::int64_t phase) {
    PresentationPacing pacing;
    pacing.set_refresh_ns(kRefresh);
    static_cast<void>(pacing.begin_stream(1, frames.front().offered));
    Played run;
    std::int64_t vsync = frames.front().offered - frames.front().offered % kRefresh + phase;
    const std::int64_t end = frames.back().offered + 100 * kMs;
    std::size_t next = 0;
    std::optional<std::size_t> pending;
    while (next < frames.size() || vsync <= end) {
        if (next < frames.size() && (vsync > end || frames[next].offered <= vsync)) {
            if (auto lost = pacing.offer(next + 1, frames[next].stamp, frames[next].offered)) {
                run.lost.push_back(*lost);
            }
            pending = next++;
            continue;
        }
        if (pacing.pass(vsync)) { run.drawn.emplace_back(*pending, vsync); }
        vsync += kRefresh;
    }
    run.stats = pacing.stats();
    return run;
}

std::int64_t p99(std::vector<std::int64_t> values) {
    std::sort(values.begin(), values.end());
    return values.empty() ? 0 : values[values.size() * 99 / 100];
}

TEST(PresentationPacingReplay, PhonePacingIsSmoothAgainstThePhoneAndOnTimeAgainstItsSlots) {
    const auto phone_frames = replay_capture(true);
    const auto arrival_frames = replay_capture(false);
    const Played phone = play(phone_frames, 4 * kMs);
    const Played arrival = play(arrival_frames, 4 * kMs);
    ASSERT_GT(phone_frames.size(), 2'000U);
    for (const auto* run : {&phone, &arrival}) {
        EXPECT_EQ(run->stats.presented + run->stats.superseded + run->stats.stream_end, run->stats.offered);
    }
    // 1 of 2,159 superseded against 390 (at the time of writing).
    EXPECT_LE(phone.stats.superseded, 5U);
    EXPECT_GT(arrival.stats.superseded, 300U);

    // Smoothness against the phone's own spacing, after the first 10 s as in
    // #256: p99 8.4 ms against 116.6 ms.
    const auto spacing = [](const Played& run, const std::vector<Frame>& frames) {
        std::vector<std::int64_t> off;
        for (std::size_t i = 1; i < run.drawn.size(); ++i) {
            if (run.drawn[i - 1].second < kT0 + 10'000 * kMs) { continue; }
            const auto drawn = run.drawn[i].second - run.drawn[i - 1].second;
            const auto phone_gap = frames[run.drawn[i].first].phone_ns - frames[run.drawn[i - 1].first].phone_ns;
            off.push_back(std::llabs(drawn - phone_gap));
        }
        return p99(off);
    };
    EXPECT_LE(spacing(phone, phone_frames), kRefresh);
    EXPECT_GT(spacing(arrival, arrival_frames), 100 * kMs);

    // Paint against the receiver's slot: within two refreshes at p99.
    std::vector<std::int64_t> lateness;
    for (const auto& [index, at] : phone.drawn) { lateness.push_back(at - phone_frames[index].slot); }
    EXPECT_LE(p99(lateness), 2 * kRefresh);
}

} // namespace
