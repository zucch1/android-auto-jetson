// SPDX-License-Identifier: GPL-3.0-or-later
// #85 PR 7 (docs/gpu-video.md §12): the presenter's one-slot record of what it
// did with each frame, the isolated file log it is written to, and a replay
// of the A26 Wi-Fi capture through the real #256 content clock. Lateness and
// causes are judged by tools/perf/aa_video_pacing.py (tests/perf).
#include <aa/diagnostics/PacingLog.hpp>
#include <aa/display/PresentationPacing.hpp>
#include <aa/display/UploadPacing.hpp>

#include "VideoContentClock.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <regex>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using aa::display::PresentationPacing;
using aa::diagnostics::RecordFileLog;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kRefresh = 16'666'667;
constexpr std::int64_t kT0 = 10'000 * kMs;

using Kind = PresentationPacing::Kind;

TEST(PresentationPacing, EveryOfferGetsExactlyOneOutcome) {
    PresentationPacing pacing;
    pacing.set_refresh_ns(kRefresh);
    pacing.set_generation(1);
    EXPECT_FALSE(pacing.offer(1, 100, kT0 + 1 * kMs));
    const auto replaced = pacing.offer(2, 200, kT0 + 3 * kMs);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(replaced->kind, Kind::superseded);
    EXPECT_EQ(replaced->frame, 1U);
    EXPECT_EQ(replaced->by_frame, 2U);
    EXPECT_EQ(replaced->by_timestamp_ns, 200U);
    EXPECT_EQ(replaced->offered_ns, kT0 + 1 * kMs);
    EXPECT_EQ(replaced->at_ns, kT0 + 3 * kMs);
    EXPECT_EQ(replaced->owed_since_ns, kT0 + 1 * kMs);
    EXPECT_EQ(replaced->last_pass_ns, 0); // no pass yet
    EXPECT_EQ(replaced->refresh_ns, kRefresh);
    // A third frame before any pass: still owed since the first.
    const auto again = pacing.offer(3, 300, kT0 + 5 * kMs);
    ASSERT_TRUE(again);
    EXPECT_EQ(again->owed_since_ns, kT0 + 1 * kMs);

    const auto drawn = pacing.pass(kT0 + 16 * kMs);
    ASSERT_TRUE(drawn);
    EXPECT_EQ(drawn->kind, Kind::presented);
    EXPECT_EQ(drawn->frame, 3U);
    EXPECT_EQ(drawn->at_ns, kT0 + 16 * kMs);
    EXPECT_FALSE(pacing.pass(kT0 + 33 * kMs)); // a redraw presents nothing new

    EXPECT_FALSE(pacing.offer(4, 400, kT0 + 40 * kMs));
    const auto dropped = pacing.discard(kT0 + 41 * kMs);
    ASSERT_TRUE(dropped);
    EXPECT_EQ(dropped->kind, Kind::discarded);
    EXPECT_EQ(dropped->frame, 4U);
    EXPECT_EQ(dropped->last_pass_ns, kT0 + 16 * kMs);
    EXPECT_FALSE(pacing.discard(kT0 + 42 * kMs));
    EXPECT_FALSE(pacing.pass(kT0 + 50 * kMs));
}

TEST(PresentationPacing, APendingFrameKeepsItsGenerationAcrossAStreamChange) {
    // Profile reopen: the widget still paints the frame it holds, so the
    // recorder neither discards it nor moves it to the new generation.
    PresentationPacing pacing;
    pacing.set_generation(1);
    EXPECT_FALSE(pacing.offer(10, 1000, kT0));
    pacing.set_generation(2);
    const auto drawn = pacing.pass(kT0 + 10 * kMs);
    ASSERT_TRUE(drawn);
    EXPECT_EQ(drawn->kind, Kind::presented);
    EXPECT_EQ(drawn->generation, 1U);
    EXPECT_FALSE(pacing.discard(kT0 + 11 * kMs));
    EXPECT_FALSE(pacing.offer(11, 1001, kT0 + 20 * kMs));
    const auto next = pacing.pass(kT0 + 30 * kMs);
    ASSERT_TRUE(next);
    EXPECT_EQ(next->generation, 2U);
}

TEST(PresentationPacing, RefreshIsTheOneInEffectAtEachOutcome) {
    PresentationPacing pacing;
    EXPECT_FALSE(pacing.offer(1, 100, kT0));
    pacing.set_refresh_ns(kRefresh);
    const auto a = pacing.pass(kT0 + kMs);
    ASSERT_TRUE(a);
    EXPECT_EQ(a->refresh_ns, kRefresh);
    pacing.set_refresh_ns(std::nullopt); // moved to a screen with no rate
    EXPECT_FALSE(pacing.offer(2, 200, kT0 + 2 * kMs));
    const auto b = pacing.pass(kT0 + 3 * kMs);
    ASSERT_TRUE(b);
    EXPECT_EQ(b->refresh_ns, 0);
    EXPECT_NE(PresentationPacing::json(*b).find("\"refresh_ns\":null"), std::string::npos);
    pacing.set_refresh_ns(0);
    EXPECT_FALSE(pacing.offer(3, 300, kT0 + 4 * kMs));
    EXPECT_EQ(pacing.pass(kT0 + 5 * kMs)->refresh_ns, 0);
}

TEST(PresentationPacing, TimestampsAreCarriedUnchangedOverTheWholeUnsignedRange) {
    PresentationPacing pacing;
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
    constexpr std::uint64_t kHigh = std::uint64_t{1} << 63;
    EXPECT_FALSE(pacing.offer(1, kHigh, kT0));
    const auto replaced = pacing.offer(2, kMax, kT0 + kMs);
    ASSERT_TRUE(replaced);
    const auto json = PresentationPacing::json(*replaced);
    EXPECT_NE(json.find("\"timestamp_ns\":9223372036854775808,"), std::string::npos) << json;
    EXPECT_NE(json.find("\"by_timestamp_ns\":18446744073709551615,"), std::string::npos) << json;
}

TEST(PresentationPacing, OutcomeJson) {
    PresentationPacing pacing;
    pacing.set_refresh_ns(kRefresh);
    pacing.set_generation(3);
    EXPECT_FALSE(pacing.offer(1, 100, kT0 + kMs));
    const auto replaced = pacing.offer(2, 200, kT0 + 2 * kMs);
    ASSERT_TRUE(replaced);
    EXPECT_EQ(PresentationPacing::json(*replaced),
              "{\"event\":\"video_outcome\",\"kind\":\"superseded\",\"frame\":1,\"timestamp_ns\":100,"
              "\"generation\":3,\"offered_ns\":10001000000,\"at_ns\":10002000000,\"by_frame\":2,"
              "\"by_timestamp_ns\":200,\"owed_since_ns\":10001000000,\"last_pass_ns\":null,"
              "\"refresh_ns\":16666667}\n");
    EXPECT_EQ(PresentationPacing::json(*pacing.pass(kT0 + 16 * kMs)),
              "{\"event\":\"video_outcome\",\"kind\":\"presented\",\"frame\":2,\"timestamp_ns\":200,"
              "\"generation\":3,\"offered_ns\":10002000000,\"at_ns\":10016000000,"
              "\"owed_since_ns\":10001000000,\"last_pass_ns\":null,\"refresh_ns\":16666667}\n");
}

// ---- The isolated file log.

struct Probe final {
    std::uint64_t value;
};
std::string probe_json(const Probe& probe) { return "{\"v\":" + std::to_string(probe.value) + "}\n"; }

std::string read_file(const std::string& path) {
    std::ifstream in(path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

TEST(RecordFileLog, WritesInOrderAndEndsWithTheDropCount) {
    const auto path = testing::TempDir() + "pacing_log_order.jsonl";
    {
        auto log = RecordFileLog<Probe>::open(path, probe_json, 8);
        ASSERT_TRUE(log);
        for (std::uint64_t i = 1; i <= 3; ++i) { EXPECT_TRUE(log->push(Probe{i})); }
        log->flush();
        EXPECT_EQ(read_file(path), "{\"v\":1}\n{\"v\":2}\n{\"v\":3}\n");
    }
    EXPECT_EQ(read_file(path), "{\"v\":1}\n{\"v\":2}\n{\"v\":3}\n{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":0}\n");
}

TEST(RecordFileLog, AFullRingDropsAndCountsWithoutWaiting) {
    // The writer is held inside a format call; pushes beyond the ring drop at once.
    static std::mutex gate;
    std::unique_lock hold(gate);
    const auto path = testing::TempDir() + "pacing_log_full.jsonl";
    std::uint64_t dropped = 0;
    {
        auto log = RecordFileLog<Probe>::open(path, [](const Probe& probe) {
            std::lock_guard wait(gate);
            return probe_json(probe);
        }, 4);
        ASSERT_TRUE(log);
        EXPECT_TRUE(log->push(Probe{0})); // the writer takes it and blocks in format
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const auto before = std::chrono::steady_clock::now();
        std::size_t accepted = 0;
        for (std::uint64_t i = 1; i <= 100; ++i) { accepted += log->push(Probe{i}) ? 1U : 0U; }
        EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds(50));
        EXPECT_EQ(accepted, 4U);
        dropped = log->dropped();
        EXPECT_EQ(dropped, 96U);
        hold.unlock();
    }
    const auto text = read_file(path);
    EXPECT_NE(text.find("{\"event\":\"pacing_log_end\",\"dropped\":96,\"io_errors\":0}\n"), std::string::npos) << text;
}

TEST(PresentationPacing, ARefreshChangeOrAStreamEndForgetsThePhaseAnchor) {
    PresentationPacing pacing;
    pacing.set_refresh_ns(kRefresh);
    pacing.set_generation(1);
    EXPECT_FALSE(pacing.offer(1, 100, kT0));
    ASSERT_TRUE(pacing.pass(kT0 + 5 * kMs));
    // Same period: the anchor stays.
    pacing.set_refresh_ns(kRefresh);
    EXPECT_FALSE(pacing.offer(2, 200, kT0 + 10 * kMs));
    pacing.set_refresh_ns(20 * kMs); // 50 Hz, phase unknown from here
    const auto lost = pacing.offer(3, 300, kT0 + 12 * kMs);
    ASSERT_TRUE(lost);
    EXPECT_EQ(lost->last_pass_ns, 0);
    EXPECT_EQ(lost->refresh_ns, 20 * kMs);
    EXPECT_EQ(lost->generation, 1U);
    // A pass at the new period sets the new anchor.
    ASSERT_TRUE(pacing.pass(kT0 + 27 * kMs));
    EXPECT_FALSE(pacing.offer(4, 400, kT0 + 30 * kMs));
    const auto anchored = pacing.offer(5, 500, kT0 + 31 * kMs);
    ASSERT_TRUE(anchored);
    EXPECT_EQ(anchored->last_pass_ns, kT0 + 27 * kMs);
    // Unknown is a change too.
    pacing.set_refresh_ns(std::nullopt);
    const auto unknown = pacing.offer(6, 600, kT0 + 32 * kMs);
    ASSERT_TRUE(unknown);
    EXPECT_EQ(unknown->last_pass_ns, 0);
    // forget_phase (stream teardown, idle) keeps the pending frame and its outcome.
    pacing.set_refresh_ns(kRefresh);
    ASSERT_TRUE(pacing.pass(kT0 + 40 * kMs));
    EXPECT_FALSE(pacing.offer(7, 700, kT0 + 41 * kMs));
    pacing.forget_phase();
    pacing.set_generation(2);
    const auto kept = pacing.pass(kT0 + 50 * kMs);
    ASSERT_TRUE(kept);
    EXPECT_EQ(kept->frame, 7U);
    EXPECT_EQ(kept->generation, 1U);
    EXPECT_EQ(kept->last_pass_ns, 0);
    // A discard forgets it as well.
    EXPECT_FALSE(pacing.offer(8, 800, kT0 + 60 * kMs));
    ASSERT_TRUE(pacing.discard(kT0 + 61 * kMs));
    EXPECT_FALSE(pacing.offer(9, 900, kT0 + 62 * kMs));
    EXPECT_EQ(pacing.offer(10, 1000, kT0 + 63 * kMs)->last_pass_ns, 0);
}

// A stream whose writes fail while `failing` is set (ENOSPC), then recover.
struct FlakyFile final {
    std::atomic<bool> failing{false};
    std::string written;
    std::mutex mutex;
};

std::FILE* flaky_stream(FlakyFile& state) {
    cookie_io_functions_t io{};
    io.write = [](void* cookie, const char* data, std::size_t size) -> ssize_t {
        auto& flaky = *static_cast<FlakyFile*>(cookie);
        if (flaky.failing.load()) {
            errno = ENOSPC;
            return -1;
        }
        std::lock_guard lock(flaky.mutex);
        flaky.written.append(data, size);
        return static_cast<ssize_t>(size);
    };
    std::FILE* file = fopencookie(&state, "w", io);
    if (file != nullptr) { std::setvbuf(file, nullptr, _IONBF, 0); }
    return file;
}

TEST(RecordFileLog, AFailedBatchStaysVisibleAfterRecovery) {
    FlakyFile flaky;
    {
        auto log = RecordFileLog<Probe>::adopt(flaky_stream(flaky), probe_json, 8);
        ASSERT_TRUE(log);
        EXPECT_TRUE(log->push(Probe{1}));
        log->flush();
        flaky.failing.store(true);
        EXPECT_TRUE(log->push(Probe{2}));
        EXPECT_TRUE(log->push(Probe{3}));
        log->flush();
        flaky.failing.store(false); // the disk has room again
        EXPECT_TRUE(log->push(Probe{4}));
        log->flush();
        EXPECT_GE(log->io_errors(), 2U);
        EXPECT_EQ(log->dropped(), 0U);
    }
    std::lock_guard lock(flaky.mutex);
    EXPECT_EQ(flaky.written.rfind("{\"v\":1}\n", 0), 0U) << flaky.written;
    EXPECT_NE(flaky.written.find("{\"v\":4}\n"), std::string::npos) << flaky.written;
    EXPECT_EQ(flaky.written.find("{\"v\":2}"), std::string::npos) << flaky.written;
    EXPECT_TRUE(std::regex_search(flaky.written, std::regex{
        "\\{\"event\":\"pacing_log_end\",\"dropped\":0,\"io_errors\":[1-9][0-9]*\\}\n$"})) << flaky.written;
}

TEST(RecordFileLog, AnUnopenableFileGivesNoLog) {
    EXPECT_FALSE(RecordFileLog<Probe>::open("/nonexistent-dir/pacing.jsonl", probe_json));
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
    std::size_t offered{};
    std::size_t superseded{};
    std::vector<std::pair<std::size_t, std::int64_t>> drawn{}; // frame index, pass time
};

// The recorder driven at 60 Hz passes, offers first at the same instant.
Played play(const std::vector<Frame>& frames, std::int64_t phase) {
    PresentationPacing pacing;
    pacing.set_refresh_ns(kRefresh);
    pacing.set_generation(1);
    Played run;
    std::int64_t vsync = frames.front().offered - frames.front().offered % kRefresh + phase;
    const std::int64_t end = frames.back().offered + 100 * kMs;
    std::size_t next = 0;
    std::optional<std::size_t> pending;
    while (next < frames.size() || vsync <= end) {
        if (next < frames.size() && (vsync > end || frames[next].offered <= vsync)) {
            if (pacing.offer(next + 1, frames[next].stamp, frames[next].offered)) { ++run.superseded; }
            ++run.offered;
            pending = next++;
            continue;
        }
        if (pacing.pass(vsync)) { run.drawn.emplace_back(*pending, vsync); }
        vsync += kRefresh;
    }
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
        EXPECT_EQ(run->drawn.size() + run->superseded, run->offered);
    }
    // 1 of 2,159 superseded against 390 (at the time of writing).
    EXPECT_LE(phone.superseded, 5U);
    EXPECT_GT(arrival.superseded, 300U);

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

// #282: the gpu_upload presenter decides on its render thread; the GUI thread
// hears of it later. UploadPacing builds each outcome from timestamped facts.
using aa::display::UploadPacing;
using aa::display::UploadReportRing;
using Fate = UploadPacing::Fate;

struct UploadRecorder final {
    UploadPacing upload;
    std::vector<PresentationPacing::Outcome> out;
    auto sink() {
        return [this](const PresentationPacing::Outcome& outcome) { out.push_back(outcome); };
    }
    // Publication token = 10 * frame unless given; timestamp = 100 * frame.
    void published(std::uint64_t frame, std::int64_t at, std::uint64_t token = 0) {
        upload.published(token ? token : frame * 10, frame, frame * 100, at, sink());
    }
    void drawn(std::uint64_t frame, std::int64_t at, std::uint64_t token = 0) {
        upload.reported({token ? token : frame * 10, Fate::drawn, at, 0, 0}, sink());
    }
    void dropped(std::uint64_t frame, std::int64_t at) { upload.reported({frame * 10, Fate::dropped, at, 0, 0}, sink()); }
    void superseded(std::uint64_t frame, std::uint64_t by, std::int64_t at) {
        upload.reported({frame * 10, Fate::superseded, at, by, by * 100, by * 10}, sink());
    }
    void finish(std::int64_t at) { upload.finish(at, sink()); }
};

void expect_well_formed(const std::vector<PresentationPacing::Outcome>& out) {
    for (const auto& o : out) {
        EXPECT_GE(o.at_ns, o.offered_ns) << o.frame;
        EXPECT_LE(o.owed_since_ns, o.offered_ns) << o.frame;
        EXPECT_LT(o.last_pass_ns, o.at_ns) << o.frame;
    }
}

TEST(UploadPacing, OfferThenDrawIsPresentedAtTheDrawWithTheMailboxEntryKept) {
    UploadRecorder r;
    r.upload.set_refresh_ns(kRefresh, kT0);
    r.upload.set_generation(3);
    r.published(1, kT0 + 1 * kMs);
    EXPECT_TRUE(r.out.empty()); // nothing is judged before the scene reports it
    r.drawn(1, kT0 + 12 * kMs);
    ASSERT_EQ(r.out.size(), 1U);
    EXPECT_EQ(r.out[0].kind, Kind::presented);
    EXPECT_EQ(r.out[0].frame, 1U);
    EXPECT_EQ(r.out[0].timestamp_ns, 100U);
    EXPECT_EQ(r.out[0].generation, 3U);
    EXPECT_EQ(r.out[0].offered_ns, kT0 + 1 * kMs);
    EXPECT_EQ(r.out[0].owed_since_ns, kT0 + 1 * kMs);
    EXPECT_EQ(r.out[0].at_ns, kT0 + 12 * kMs);
    EXPECT_EQ(r.out[0].last_pass_ns, 0);
    EXPECT_EQ(r.out[0].refresh_ns, kRefresh);
    EXPECT_EQ(r.upload.in_flight(), 0U);
}

TEST(UploadPacing, AFrameDrawnBeforeItsReportArrivesIsNotCalledSuperseded) {
    UploadRecorder r;
    r.published(1, kT0 + 1 * kMs);
    r.published(2, kT0 + 17 * kMs);
    r.drawn(1, kT0 + 16 * kMs);
    r.drawn(2, kT0 + 33 * kMs);
    ASSERT_EQ(r.out.size(), 2U);
    EXPECT_EQ(r.out[0].kind, Kind::presented);
    EXPECT_EQ(r.out[1].kind, Kind::presented);
    EXPECT_EQ(r.out[1].offered_ns, kT0 + 17 * kMs);
    EXPECT_EQ(r.out[1].owed_since_ns, kT0 + 17 * kMs);
    EXPECT_EQ(r.out[1].last_pass_ns, kT0 + 16 * kMs);
    expect_well_formed(r.out);
}

TEST(UploadPacing, SupersededNamesTheReplacementThatActuallyReplacedIt) {
    // Review P2-3: A is still current in the renderer; C replaces B in the
    // GUI mailbox and then A in the renderer. A's replacement is C, not B.
    UploadRecorder r;
    r.published(1, kT0 + 1 * kMs);  // A
    r.published(2, kT0 + 5 * kMs);  // B
    r.published(3, kT0 + 6 * kMs);  // C
    r.superseded(2, 3, kT0 + 6 * kMs);
    r.superseded(1, 3, kT0 + 9 * kMs);
    r.drawn(3, kT0 + 16 * kMs);
    ASSERT_EQ(r.out.size(), 3U);
    EXPECT_EQ(r.out[0].kind, Kind::superseded);
    EXPECT_EQ(r.out[0].frame, 1U);
    EXPECT_EQ(r.out[0].by_frame, 3U);
    EXPECT_EQ(r.out[0].by_timestamp_ns, 300U);
    EXPECT_EQ(r.out[0].at_ns, kT0 + 9 * kMs);
    EXPECT_EQ(r.out[1].kind, Kind::superseded);
    EXPECT_EQ(r.out[1].by_frame, 3U);
    EXPECT_EQ(r.out[1].at_ns, kT0 + 6 * kMs);
    EXPECT_EQ(r.out[2].kind, Kind::presented);
    EXPECT_EQ(r.out[2].owed_since_ns, kT0 + 1 * kMs); // owed since the first
    expect_well_formed(r.out);
}

TEST(UploadPacing, ReportsAreWrittenInPublishOrder) {
    UploadRecorder r;
    r.published(1, kT0 + 1 * kMs);
    r.published(2, kT0 + 2 * kMs);
    r.drawn(2, kT0 + 16 * kMs);
    EXPECT_TRUE(r.out.empty());
    r.superseded(1, 2, kT0 + 2 * kMs);
    ASSERT_EQ(r.out.size(), 2U);
    EXPECT_EQ(r.out[0].frame, 1U);
    EXPECT_EQ(r.out[1].frame, 2U);
}

TEST(UploadPacing, DroppedFramesAreDiscardedAndResetThePhaseWhenDropped) {
    UploadRecorder r;
    r.published(1, kT0 + 1 * kMs);
    r.drawn(1, kT0 + 16 * kMs);
    r.published(2, kT0 + 20 * kMs);
    r.dropped(2, kT0 + 21 * kMs); // hidden, credits, invalidated, failed
    r.published(3, kT0 + 30 * kMs);
    r.drawn(3, kT0 + 33 * kMs);
    ASSERT_EQ(r.out.size(), 3U);
    EXPECT_EQ(r.out[1].kind, Kind::discarded);
    EXPECT_EQ(r.out[1].at_ns, kT0 + 21 * kMs);
    EXPECT_EQ(r.out[1].last_pass_ns, kT0 + 16 * kMs);
    EXPECT_EQ(r.out[2].last_pass_ns, 0); // the discard lost the phase
    EXPECT_EQ(r.out[2].owed_since_ns, kT0 + 30 * kMs);
}

TEST(UploadPacing, ALateReportDoesNotUndoAPhaseResetOrUseALaterRefresh) {
    // Review P2-2: A draws before a stream reopen and a refresh change, but
    // its report arrives after both.
    UploadRecorder r;
    r.upload.set_refresh_ns(kRefresh, kT0);
    r.published(1, kT0 + 1 * kMs);
    r.upload.set_generation(2);
    r.upload.forget_phase(kT0 + 20 * kMs);              // reopen after A's draw
    r.upload.set_refresh_ns(8'333'333, kT0 + 25 * kMs); // 120 Hz from here
    r.published(2, kT0 + 30 * kMs);
    r.drawn(1, kT0 + 16 * kMs); // A drew at 60 Hz, before the reopen
    r.drawn(2, kT0 + 40 * kMs);
    ASSERT_EQ(r.out.size(), 2U);
    EXPECT_EQ(r.out[0].refresh_ns, kRefresh);
    EXPECT_EQ(r.out[0].generation, 0U);
    EXPECT_EQ(r.out[1].generation, 2U);
    EXPECT_EQ(r.out[1].last_pass_ns, 0); // A's draw is before the reset
    EXPECT_EQ(r.out[1].refresh_ns, 8'333'333);
    // A pass after the reset anchors the next frame again.
    r.published(3, kT0 + 45 * kMs);
    r.drawn(3, kT0 + 48 * kMs);
    EXPECT_EQ(r.out[2].last_pass_ns, kT0 + 40 * kMs);
}

// aa_video_pacing.py classify(): presenter_stall when 2 * (at - owed) >= 3 * refresh.
bool presenter_stall(const PresentationPacing::Outcome& o) {
    return o.refresh_ns > 0 && 2 * (o.at_ns - o.owed_since_ns) >= 3 * o.refresh_ns;
}

TEST(UploadPacing, OwedSinceFollowsWhatHappenedWhenNotTheOrderItIsWritten) {
    // Bot review P2-A (60 Hz): A at 0, B at 24 ms, C replaces B at 26 ms,
    // A draws at 28 ms. No pass came between A's offer and B's replacement:
    // B was owed since 0, a 26 ms stall, though A is written first.
    UploadRecorder r;
    r.upload.set_refresh_ns(kRefresh, kT0 - 100 * kMs);
    r.published(1, kT0);            // A
    r.published(2, kT0 + 24 * kMs); // B
    r.published(3, kT0 + 26 * kMs); // C
    r.superseded(2, 3, kT0 + 26 * kMs);
    r.drawn(1, kT0 + 28 * kMs);
    r.drawn(3, kT0 + 44 * kMs);
    ASSERT_EQ(r.out.size(), 3U);
    EXPECT_EQ(r.out[0].owed_since_ns, kT0);
    EXPECT_EQ(r.out[1].kind, Kind::superseded);
    EXPECT_EQ(r.out[1].owed_since_ns, kT0); // not B's own 24 ms
    EXPECT_TRUE(presenter_stall(r.out[1]));
    // A's pass did not draw B's chain: C, which replaced B, inherits B's
    // debt (from 24 ms), not A's.
    EXPECT_EQ(r.out[2].owed_since_ns, kT0 + 24 * kMs);
    expect_well_formed(r.out);
}

TEST(UploadPacing, MailboxDebtSurvivesAnUnrelatedOlderFramesPass) {
    // Bot review P2-1 (60 Hz): A at 0; B at 5 ms while A renders; A draws
    // at 10 ms; C replaces B at 12 ms; D replaces C at 32 ms before the
    // renderer took C. B's chain was pending from 5 ms through A's draw.
    UploadRecorder r;
    r.upload.set_refresh_ns(kRefresh, kT0 - 100 * kMs);
    r.published(1, kT0);            // A
    r.published(2, kT0 + 5 * kMs);  // B
    r.drawn(1, kT0 + 10 * kMs);
    r.published(3, kT0 + 12 * kMs); // C
    r.superseded(2, 3, kT0 + 12 * kMs);
    r.published(4, kT0 + 32 * kMs); // D
    r.superseded(3, 4, kT0 + 32 * kMs);
    r.drawn(4, kT0 + 40 * kMs);
    ASSERT_EQ(r.out.size(), 4U);
    EXPECT_EQ(r.out[1].frame, 2U);
    EXPECT_EQ(r.out[1].owed_since_ns, kT0 + 5 * kMs);
    EXPECT_EQ(r.out[2].frame, 3U);
    EXPECT_EQ(r.out[2].kind, Kind::superseded);
    EXPECT_EQ(r.out[2].owed_since_ns, kT0 + 5 * kMs); // not C's own 12 ms
    EXPECT_TRUE(presenter_stall(r.out[2]));            // 27 ms without drawing B's chain
    EXPECT_EQ(r.out[3].owed_since_ns, kT0 + 5 * kMs);
    expect_well_formed(r.out);
}

TEST(UploadPacing, APrePassSupersessionDoesNotCarryDebtPastThePass) {
    // The reverse: X is replaced by Y before a pass draws Y; Z, offered after
    // that pass, is owed only since its own offer.
    UploadRecorder r;
    r.upload.set_refresh_ns(kRefresh, kT0 - 100 * kMs);
    r.published(1, kT0);           // X
    r.published(2, kT0 + 2 * kMs); // Y
    r.published(3, kT0 + 20 * kMs); // Z
    r.superseded(1, 2, kT0 + 2 * kMs);
    r.drawn(2, kT0 + 16 * kMs);
    r.drawn(3, kT0 + 33 * kMs);
    ASSERT_EQ(r.out.size(), 3U);
    EXPECT_EQ(r.out[0].owed_since_ns, kT0);
    EXPECT_EQ(r.out[1].owed_since_ns, kT0);
    EXPECT_EQ(r.out[2].owed_since_ns, kT0 + 20 * kMs);
    EXPECT_FALSE(presenter_stall(r.out[2]));
}

TEST(UploadPacing, TheRefreshIsTheOneInEffectAtTheDrawNotAtTheDrain) {
    // Bot review P2-B: published at 60 Hz, the screen goes to 120 Hz before
    // the draw, and the report is drained after both.
    constexpr std::int64_t k120 = 8'333'333;
    UploadRecorder r;
    r.upload.set_refresh_ns(kRefresh, kT0 - 100 * kMs);
    r.published(1, kT0);
    r.drawn(1, kT0 + 10 * kMs);
    r.published(2, kT0 + 12 * kMs);
    r.upload.set_refresh_ns(k120, kT0 + 15 * kMs); // seen on its signal
    r.upload.reported({20, Fate::drawn, kT0 + 20 * kMs, 0, 0, 0, k120}, r.sink());
    ASSERT_EQ(r.out.size(), 2U);
    EXPECT_EQ(r.out[0].refresh_ns, kRefresh);
    EXPECT_EQ(r.out[1].refresh_ns, k120);
    EXPECT_EQ(r.out[1].last_pass_ns, 0); // the 60 Hz phase does not carry over
    // The next draw at the new rate anchors on the first 120 Hz pass.
    r.published(3, kT0 + 30 * kMs);
    r.upload.reported({30, Fate::drawn, kT0 + 36 * kMs, 0, 0, 0, k120}, r.sink());
    EXPECT_EQ(r.out[2].refresh_ns, k120);
    EXPECT_EQ(r.out[2].last_pass_ns, kT0 + 20 * kMs);
}

TEST(UploadPacing, ADrawWhoseRateDisagreesWithTheHistoryHasUnknownRateAndPhase) {
    // The render side saw 60 Hz at a time the history already says 120 Hz
    // (or the reverse): the timing is not established, so both are unknown
    // and aa_video_pacing.py judges nothing from it (indeterminate).
    constexpr std::int64_t k120 = 8'333'333;
    UploadRecorder r;
    r.upload.set_refresh_ns(kRefresh, kT0 - 100 * kMs);
    r.published(1, kT0);
    r.drawn(1, kT0 + 10 * kMs);
    r.upload.set_refresh_ns(k120, kT0 + 15 * kMs);
    r.upload.forget_phase(kT0 + 15 * kMs);
    r.published(2, kT0 + 16 * kMs);
    r.drawn(2, kT0 + 20 * kMs);
    r.published(3, kT0 + 21 * kMs);
    r.upload.reported({30, Fate::drawn, kT0 + 25 * kMs, 0, 0, 0, kRefresh}, r.sink());
    ASSERT_EQ(r.out.size(), 3U);
    EXPECT_EQ(r.out[2].refresh_ns, 0);
    EXPECT_EQ(r.out[2].last_pass_ns, 0);
    EXPECT_FALSE(presenter_stall(r.out[2]));
    // Bot review P2-2: the untrusted draw is no phase anchor. A supersession
    // and a draw at the expected rate after it have no anchor from it.
    r.published(4, kT0 + 26 * kMs);
    r.published(5, kT0 + 27 * kMs);
    r.superseded(4, 5, kT0 + 27 * kMs);
    r.upload.reported({50, Fate::drawn, kT0 + 33 * kMs, 0, 0, 0, k120}, r.sink());
    ASSERT_EQ(r.out.size(), 5U);
    EXPECT_EQ(r.out[3].kind, Kind::superseded);
    EXPECT_EQ(r.out[3].refresh_ns, k120);
    EXPECT_EQ(r.out[3].last_pass_ns, 0); // not the untrusted 25 ms draw
    EXPECT_EQ(r.out[4].last_pass_ns, 0);
    // A consistent draw re-establishes the phase.
    r.published(6, kT0 + 40 * kMs);
    r.upload.reported({60, Fate::drawn, kT0 + 41 * kMs, 0, 0, 0, k120}, r.sink());
    EXPECT_EQ(r.out[5].last_pass_ns, kT0 + 33 * kMs);
}

TEST(UploadPacing, ARefreshChangeBetweenDrawAndSwapMakesTheDrawUntrusted) {
    // The carried period is read at the swap. A change the GUI saw after the
    // draw but before the swap makes the carried value disagree with the
    // history at the draw time: unknown rate and phase, and no anchor.
    constexpr std::int64_t k120 = 8'333'333;
    UploadRecorder r;
    r.upload.set_refresh_ns(k120, kT0 - 100 * kMs);
    r.published(1, kT0);
    r.drawn(1, kT0 + 5 * kMs);
    r.published(2, kT0 + 10 * kMs);
    r.upload.set_refresh_ns(kRefresh, kT0 + 21 * kMs);  // seen after the draw at 20 ms
    r.upload.reported({20, Fate::drawn, kT0 + 20 * kMs, 0, 0, 0, kRefresh}, r.sink()); // read at the swap
    ASSERT_EQ(r.out.size(), 2U);
    EXPECT_EQ(r.out[1].refresh_ns, 0);
    EXPECT_EQ(r.out[1].last_pass_ns, 0);
    r.published(3, kT0 + 30 * kMs);
    r.upload.reported({30, Fate::drawn, kT0 + 40 * kMs, 0, 0, 0, kRefresh}, r.sink());
    EXPECT_EQ(r.out[2].refresh_ns, kRefresh);
    EXPECT_EQ(r.out[2].last_pass_ns, 0); // the change at 21 ms reset the phase
}

TEST(UploadPacing, FinishWritesReportsBufferedBehindAnUnreportedFrame) {
    // Review P2-1: B's draw is reported, A's is not; teardown must not turn
    // B into a discard.
    UploadRecorder r;
    r.published(1, kT0 + 1 * kMs);
    r.published(2, kT0 + 2 * kMs);
    r.drawn(2, kT0 + 16 * kMs);
    r.finish(kT0 + 30 * kMs);
    ASSERT_EQ(r.out.size(), 2U);
    EXPECT_EQ(r.out[0].kind, Kind::discarded);
    EXPECT_EQ(r.out[0].frame, 1U);
    EXPECT_EQ(r.out[0].at_ns, kT0 + 30 * kMs);
    EXPECT_EQ(r.out[1].kind, Kind::presented);
    EXPECT_EQ(r.out[1].frame, 2U);
    EXPECT_EQ(r.out[1].at_ns, kT0 + 16 * kMs);
    EXPECT_EQ(r.upload.in_flight(), 0U);
    r.drawn(1, kT0 + 40 * kMs); // a late report for an ended frame is ignored
    r.finish(kT0 + 50 * kMs);
    EXPECT_EQ(r.out.size(), 2U);
}

TEST(UploadPacing, AFullWindowEndsOnlyItsOldestUnreportedFrame) {
    UploadRecorder r;
    r.published(1, kT0);
    r.published(2, kT0 + 1);
    r.drawn(2, kT0 + 5 * kMs); // buffered behind 1
    for (std::uint64_t f = 3; f <= UploadPacing::kWindow; ++f) { r.published(f, kT0 + static_cast<std::int64_t>(f)); }
    EXPECT_TRUE(r.out.empty());
    EXPECT_EQ(r.upload.take_evicted(), 0U);
    r.published(UploadPacing::kWindow + 1, kT0 + 6 * kMs);
    EXPECT_EQ(r.upload.take_evicted(), 1U); // counted for the log footer
    EXPECT_EQ(r.upload.take_evicted(), 0U);
    ASSERT_EQ(r.out.size(), 2U);
    EXPECT_EQ(r.out[0].kind, Kind::discarded);
    EXPECT_EQ(r.out[0].frame, 1U);
    EXPECT_EQ(r.out[1].kind, Kind::presented);
    EXPECT_EQ(r.out[1].frame, 2U);
}

TEST(UploadPacing, ALateReportCannotSettleALaterPublicationOfTheSameFrame) {
    // Review P3: the same AU id and timestamp published again after a log
    // swap; the old publication's late report must not settle the new one.
    UploadRecorder r;
    r.published(5, kT0 + 1 * kMs, 1);
    r.finish(kT0 + 2 * kMs); // log swap: ended as discarded in the old log
    r.out.clear();
    r.published(5, kT0 + 10 * kMs, 2);
    r.drawn(5, kT0 + 5 * kMs, 1); // the old publication's draw
    EXPECT_TRUE(r.out.empty());
    r.drawn(5, kT0 + 20 * kMs, 2);
    ASSERT_EQ(r.out.size(), 1U);
    EXPECT_EQ(r.out[0].at_ns, kT0 + 20 * kMs);
    expect_well_formed(r.out);
}

TEST(UploadPacing, FramesKeepTheGenerationTheyWerePublishedUnder) {
    UploadRecorder r;
    r.upload.set_generation(1);
    r.published(1, kT0 + 1 * kMs);
    r.upload.set_generation(2);
    r.published(2, kT0 + 2 * kMs);
    r.drawn(1, kT0 + 16 * kMs);
    r.drawn(2, kT0 + 33 * kMs);
    ASSERT_EQ(r.out.size(), 2U);
    EXPECT_EQ(r.out[0].generation, 1U);
    EXPECT_EQ(r.out[1].generation, 2U);
}

TEST(UploadReportRing, AProducerNeverWaitsOnAStalledConsumer) {
    // Review P2-4: the render thread's report handoff takes no lock; with the
    // GUI thread not draining at all, a failure's report returns at once.
    UploadReportRing ring;
    std::atomic<bool> done{};
    std::thread producer([&] {
        for (std::size_t i = 0; i < 4 * UploadReportRing::kSize; ++i) {
            static_cast<void>(ring.push({i + 1, Fate::dropped, 1, 0, 0}));
        }
        done = true;
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done && std::chrono::steady_clock::now() < deadline) { std::this_thread::yield(); }
    EXPECT_TRUE(done.load());
    producer.join();
    EXPECT_EQ(ring.dropped(), 3 * UploadReportRing::kSize);
    for (std::size_t i = 0; i < UploadReportRing::kSize; ++i) {
        const auto report = ring.pop();
        ASSERT_TRUE(report);
        EXPECT_EQ(report->publication, i + 1);
    }
    EXPECT_FALSE(ring.pop());
}

TEST(UploadReportRing, PositionsWrapAroundSizeMax) {
    // Review P3: near SIZE_MAX a full ring must still report full, not spin.
    UploadReportRing ring(std::numeric_limits<std::size_t>::max() - 10);
    std::uint64_t next = 1;
    for (int round = 0; round < 3; ++round) {
        std::uint64_t accepted = 0;
        for (std::size_t i = 0; i < UploadReportRing::kSize + 5; ++i) {
            if (ring.push({next + i, Fate::drawn, 1, 0, 0})) { ++accepted; }
        }
        EXPECT_EQ(accepted, UploadReportRing::kSize);
        for (std::size_t i = 0; i < UploadReportRing::kSize; ++i) {
            const auto report = ring.pop();
            ASSERT_TRUE(report);
            EXPECT_EQ(report->publication, next + i);
        }
        EXPECT_FALSE(ring.pop());
        next += UploadReportRing::kSize + 5;
    }
    EXPECT_EQ(ring.dropped(), 15U);
}

TEST(RecordFileLog, LostRecordsCountInTheFooter) {
    // #282: reports the gpu_upload path lost before writing make the file
    // incomplete (aa_video_pacing.py: dropped > 0).
    const auto path = testing::TempDir() + "pacing_lost.jsonl";
    {
        auto log = RecordFileLog<PresentationPacing::Outcome>::open(path, PresentationPacing::json);
        ASSERT_TRUE(log);
        log->count_lost(2);
        log->count_lost(1);
        EXPECT_EQ(log->dropped(), 3U);
    }
    std::ifstream in(path);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    EXPECT_EQ(text, "{\"event\":\"pacing_log_end\",\"dropped\":3,\"io_errors\":0}\n");
}

TEST(UploadReportRing, ManyProducersOneConsumerLoseNothingUncounted) {
    UploadReportRing ring;
    constexpr std::uint64_t kPerThread = 20'000;
    std::vector<std::thread> producers;
    for (std::uint64_t t = 0; t < 3; ++t) {
        producers.emplace_back([&, t] {
            for (std::uint64_t i = 0; i < kPerThread; ++i) {
                static_cast<void>(ring.push({t * kPerThread + i + 1, Fate::drawn, 1, 0, 0}));
            }
        });
    }
    std::uint64_t received = 0;
    std::vector<std::uint64_t> last(3, 0);
    const auto take = [&] {
        while (const auto report = ring.pop()) {
            const auto t = (report->publication - 1) / kPerThread;
            EXPECT_GT(report->publication, last[t]); // per-producer order kept
            last[t] = report->publication;
            ++received;
        }
    };
    for (auto& producer : producers) {
        while (producer.joinable()) {
            take();
            producer.join();
        }
    }
    take();
    EXPECT_EQ(received + ring.dropped(), 3 * kPerThread);
}

} // namespace
