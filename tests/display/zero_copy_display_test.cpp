// SPDX-License-Identifier: GPL-3.0-or-later
// The reference display's route A decode sessions against a mock decoder: the
// DecodeSession seam, frames carrying leased pictures, telemetry completions
// and the report the controller reads.
#include "ZeroCopyDisplay.hpp"
#include "../../src/display/PresentationDeadlines.hpp"

#include "../consumer/gpu/GpuFakes.hpp"
#include "../consumer/gpu/MockDecoder.hpp"

#include <aa/consumer/gpu/DecoderPrewarm.hpp>
#include <aa/consumer/gpu/KnownFrame.hpp>
#include <aa/consumer/gpu/ZeroCopyPicture.hpp>

#include <aa/consumer/gpu/Bitstream.hpp>

#include "../../tools/dummy-display/producer_endpoint.hpp"
#include "../../tools/dummy-display/video_path_report.hpp"

#include <gtest/gtest.h>

#include <linux/videodev2.h>

#include <algorithm>
#include <future>
#include <thread>

namespace aa::display::zero_copy {
namespace {

namespace gpu = consumer::gpu;
namespace test = consumer::gpu::test;
using namespace std::chrono_literals;

class PassingChecker final : public gpu::KnownFrameChecker {
public:
    gpu::KnownFrameVerdict check(const gpu::GpuFrame&) override {
        return gpu::KnownFrameVerdict{true, gpu::PatternResult{100, 0, 0},
                                      gpu::ContextFinishWitness{3, true, true, true, false}, {}};
    }
};

gpu::ZeroCopyRuntime runtime(const std::shared_ptr<test::MockDecoder>& decoder) {
    gpu::LayoutEntry entry = test::test_entry();
    entry.min_coded_width = 801;
    entry.max_coded_width = 1280;
    entry.min_coded_height = 481;
    entry.max_coded_height = 720;
    entry.progress_reserve = 5;
    entry.status = gpu::EntryStatus::approved;
    entry.fingerprint = test::test_platform().canonical();
    gpu::ZeroCopyRuntime value;
    value.device = decoder;
    value.device_path = "/dev/null";
    value.checker = std::make_shared<PassingChecker>();
    value.fences = std::make_shared<test::FakeFences>();
    value.platform = test::test_platform();
    value.allowlist = std::make_shared<gpu::LayoutAllowlist>(std::vector<gpu::LayoutEntry>{entry});
    value.state = std::make_shared<gpu::GpuPathState>();
    return value;
}

std::vector<std::uint8_t> idr() {
    const auto* known = gpu::find_known_idr(protocol::VideoCodec::h264, 8, 1280, 720);
    return {known->access_unit.begin(), known->access_unit.end()};
}

TEST(ZeroCopyDisplay, DefaultBuildRefusesTheSetupAsNotBuilt) {
    if (consumer::gpu_v4l2_backend_built()) {
        GTEST_SKIP() << "built with AA_ENABLE_GPU_V4L2";
    }
    const protocol::VideoProfile profile{1280, 720, 30};
    const auto result = prepare(std::nullopt, std::span{&profile, 1});
    ASSERT_TRUE(std::holds_alternative<SetupFailure>(result));
    EXPECT_EQ(std::get<SetupFailure>(result).code, ErrorCode::channel_unsupported_capability);
    EXPECT_EQ(std::get<SetupFailure>(result).message, "gpu_zero_copy: not_built (cause AA_ENABLE_GPU_V4L2)");
}

TEST(ZeroCopyDisplay, ABlockedTelemetrySinkDoesNotHoldTheDecoderPrewarm) {
    std::promise<void> sink_started;
    auto entered = sink_started.get_future();
    std::promise<void> release_sink;
    auto unblocked = release_sink.get_future().share();
    std::vector<std::string> written;
    TelemetryWriter telemetry{[&](const std::string& line) {
        if (written.empty()) {
            sink_started.set_value();
            unblocked.wait();
        }
        written.push_back(line);
        return true;
    }};
    const auto producers = std::make_shared<ProducerEndpoint>(telemetry);
    const auto decoder = std::make_shared<test::MockDecoder>();
    gpu::DecoderPrewarm prewarm{decoder, "/dev/null"};
    auto result_queued = std::make_shared<std::promise<void>>();
    auto finished = result_queued->get_future();
    prewarm.set_log([producers, result_queued](std::string line) {
        const bool final = line.find("\"result\":\"ok\"") != std::string::npos;
        producers->enqueue(std::move(line));
        if (final) {
            result_queued->set_value();
        }
    });

    EXPECT_TRUE(prewarm.start(gpu::DecoderPrewarm::Trigger::startup));
    EXPECT_EQ(entered.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(finished.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(decoder->closes(), 1U);
    EXPECT_EQ(gpu::DecoderPrewarm::Opening{&prewarm}.wait({}), gpu::DecoderPrewarm::Wait::none);
    release_sink.set_value();
    producers->disable();
    ASSERT_TRUE(telemetry.close());
    ASSERT_EQ(written.size(), 2U);
    EXPECT_NE(written.front().find("\"result\":\"started\""), std::string::npos);
    EXPECT_NE(written.back().find("\"result\":\"ok\""), std::string::npos);
}

TEST(ZeroCopyDisplay, SessionsDeliverLeasedPicturesThroughTheDecodeSeam) {
    auto decoder = std::make_shared<test::MockDecoder>();
    const auto value = runtime(decoder);
    std::vector<consumer::DecodedFrame> frames;
    std::vector<consumer::DecodeCompletion> completions;
    std::vector<std::uint64_t> detached;
    std::mutex mutex;
    SessionHooks hooks;
    hooks.on_detach = [&](std::uint64_t generation) {
        const std::lock_guard lock{mutex};
        detached.push_back(generation);
    };
    consumer::gpu::ZeroCopyTiming timing;
    timing.drain_idle = 20ms;
    consumer::DecodeConfig config;
    config.caps = protocol::VideoProfile{1280, 720, 30};
    config.on_frame = [&](const consumer::DecodedFrame& frame) { frames.push_back(frame); };
    config.on_completion = [&](const consumer::DecodeCompletion& completion) { completions.push_back(completion); };
    auto opened = decode_sessions(value, hooks, timing)(config);
    ASSERT_TRUE(opened.has_value());
    auto& session = *opened.value();
    ipc::VideoAccessUnit unit;
    unit.frame = 7;
    unit.sequence = 70;
    unit.timestamp_ns = 1000;
    unit.payload = idr();
    ASSERT_TRUE(session.submit(unit).has_value());
    ASSERT_TRUE(session.end_of_stream().has_value());
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (frames.empty() && std::chrono::steady_clock::now() < deadline) {
        ASSERT_TRUE(session.pump(core::Milliseconds{5}).has_value());
    }
    ASSERT_EQ(frames.size(), 1U);
    EXPECT_EQ(frames[0].frame, 7U);
    EXPECT_EQ(frames[0].width, 1280U);
    EXPECT_TRUE(frames[0].i420.empty());
    ASSERT_TRUE(frames[0].gpu);
    EXPECT_EQ(frames[0].gpu->sequence, 70U);
    ASSERT_EQ(completions.size(), 1U);
    EXPECT_EQ(completions[0].cpu_copies, 0U);
    EXPECT_GE(completions[0].completed_ns, completions[0].submitted_ns);
    EXPECT_EQ(session.report().selected_element, "v4l2-nvdec");
    EXPECT_EQ(session.report().frames_delivered, 1U);
    EXPECT_FALSE(session.report().worker_fault);
    frames.clear(); // the unused lease goes back
    session.close();
    EXPECT_EQ(value.state->join_retired(5s), 0U);
    EXPECT_FALSE(value.state->restart_required());
    const std::lock_guard lock{mutex};
    EXPECT_EQ(detached.size(), 1U);
}

// #487: the factory succeeds before the owner thread opens the device, so the
// report has to tell the controller that a refusal can still follow.
TEST(ZeroCopyDisplay, ADeviceThatCannotOpenFaultsAfterTheFactorySucceeded) {
    auto decoder = std::make_shared<test::MockDecoder>(test::MockKnobs{.fail_open = true});
    const auto value = runtime(decoder);
    consumer::DecodeConfig config;
    config.caps = protocol::VideoProfile{1280, 720, 30};
    auto opened = decode_sessions(value, {}, {})(config);
    ASSERT_TRUE(opened.has_value());
    auto& session = *opened.value();
    EXPECT_TRUE(session.report().deferred_open);
    EXPECT_FALSE(session.report().worker_fault);
    ipc::VideoAccessUnit unit;
    unit.frame = 1;
    unit.sequence = 1;
    unit.timestamp_ns = 1000;
    unit.payload = idr();
    ASSERT_TRUE(session.submit(unit).has_value());
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!session.report().worker_fault && std::chrono::steady_clock::now() < deadline) {
        static_cast<void>(session.pump(core::Milliseconds{5}));
    }
    EXPECT_EQ(session.report().worker_fault, ErrorCode::channel_decode_unavailable);
    EXPECT_TRUE(session.report().deferred_open);
    EXPECT_EQ(session.report().frames_delivered, 0U);
    session.close();
    EXPECT_EQ(value.state->join_retired(5s), 0U);
    EXPECT_FALSE(value.state->restart_required()); // software may follow in this process
}

TEST(ZeroCopyDisplay, ExpiredPictureReturnsItsUnusedBufferWithOneDisposition) {
    auto decoder = std::make_shared<test::MockDecoder>();
    const auto value = runtime(decoder);
    aa::display::PresentationDeadlines deadlines;
    deadlines.submit(7, 100);
    std::vector<std::string> events;
    unsigned queued = 0;
    consumer::DecodeConfig config;
    config.caps = protocol::VideoProfile{1280, 720, 30};
    config.on_frame = [&](const consumer::DecodedFrame& frame) {
        queued = decoder->capture_queued_total();
        EXPECT_FALSE(deadlines.present(frame, 1101, [&](std::string line) { events.push_back(std::move(line)); }));
    };
    auto opened = decode_sessions(value, {}, {})(config);
    ASSERT_TRUE(opened.has_value());
    auto& session = *opened.value();
    ipc::VideoAccessUnit unit;
    unit.frame = 7;
    unit.sequence = 70;
    unit.timestamp_ns = 1000;
    unit.payload = idr();
    ASSERT_TRUE(session.submit(unit).has_value());
    // The mock keeps one picture until the next submission or flush.
    unit.frame = 8;
    unit.sequence = 71;
    unit.timestamp_ns = 2000;
    unit.payload = {0, 0, 0, 1, 0x41, 0x9a, 0x21, 0x40};
    ASSERT_TRUE(session.submit(unit).has_value());
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while ((events.empty() || decoder->capture_queued_total() == queued)
           && std::chrono::steady_clock::now() < deadline) {
        ASSERT_TRUE(session.pump(core::Milliseconds{5}).has_value());
    }
    EXPECT_GT(decoder->capture_queued_total(), queued);
    session.close();
    EXPECT_EQ(value.state->join_retired(5s), 0U);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_NE(events.front().find("video_zero_copy_disposition"), std::string::npos);
    EXPECT_NE(events.front().find(R"("cause":"presentation_deadline","frames_withheld":1)"), std::string::npos);
}

// §16 gate 7: a picture the caller never pumps still has its decode record and
// a disposition, both naming the stream and the capture generation.
TEST(ZeroCopyDisplay, PicturesNobodyPumpsKeepTheirDecodeAndDispositionRecords) {
    auto decoder = std::make_shared<test::MockDecoder>();
    const auto value = runtime(decoder);
    std::mutex mutex;
    std::vector<consumer::DecodeCompletion> completions;
    std::vector<std::string> events;
    SessionHooks hooks;
    hooks.on_event = [&](std::string line) {
        const std::lock_guard lock{mutex};
        events.push_back(std::move(line));
    };
    consumer::gpu::ZeroCopyTiming timing;
    timing.drain_idle = 20ms;
    timing.final_pickup = 20ms;
    consumer::DecodeConfig config;
    config.caps = protocol::VideoProfile{1280, 720, 30};
    config.on_completion = [&](const consumer::DecodeCompletion& completion) {
        const std::lock_guard lock{mutex};
        completions.push_back(completion);
    };
    auto opened = decode_sessions(value, hooks, timing)(config);
    ASSERT_TRUE(opened.has_value());
    auto& session = *opened.value();
    // The same stream reopens: another picture parameter set at frame 3.
    auto changed = idr();
    const auto pps = gpu::inspect_access_unit(protocol::VideoCodec::h264, changed).parameter_sets.back();
    const auto at = std::search(changed.begin(), changed.end(), pps.begin(), pps.end());
    ASSERT_NE(at, changed.end());
    at[static_cast<std::ptrdiff_t>(pps.size()) - 1] ^= 0x01;
    const std::vector<std::uint8_t> p_au{0, 0, 0, 1, 0x41, 0x9a, 0x21, 0x40};
    std::uint64_t frame = 0;
    for (const auto& payload : {idr(), p_au, changed, p_au}) {
        ipc::VideoAccessUnit unit;
        unit.frame = ++frame;
        unit.sequence = frame;
        unit.timestamp_ns = frame * 1000;
        unit.payload = payload;
        ASSERT_TRUE(session.submit(unit).has_value());
    }
    ASSERT_TRUE(session.end_of_stream().has_value());
    const auto count = [&](const std::string& what) {
        std::size_t found = 0;
        for (const auto& line : events) {
            found += line.find(what) != std::string::npos ? 1U : 0U;
        }
        return found;
    };
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    for (;;) {
        {
            const std::lock_guard lock{mutex};
            if (count("gpu_pool_reclaimed") == 2) {
                break;
            }
        }
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        std::this_thread::sleep_for(1ms);
    }
    session.close();
    EXPECT_EQ(value.state->join_retired(5s), 0U);
    const std::lock_guard lock{mutex};
    ASSERT_EQ(completions.size(), 4U);
    for (const auto& completion : completions) {
        ASSERT_TRUE(completion.capture_generation);
        EXPECT_EQ(completion.session_ns, completions[0].session_ns); // one stream
    }
    EXPECT_EQ(completions[0].capture_generation, completions[1].capture_generation);
    EXPECT_EQ(completions[2].capture_generation, completions[3].capture_generation);
    EXPECT_NE(completions[0].capture_generation, completions[2].capture_generation);
    const std::string stream = "\"stream_id\":" + std::to_string(completions[0].session_ns) + ",";
    const auto identity = [&](const consumer::DecodeCompletion& completion) {
        return "\"frame\":" + std::to_string(completion.frame) + ",\"sequence\":" + std::to_string(completion.sequence)
            + "," + stream + "\"capture_generation\":" + std::to_string(*completion.capture_generation) + ",";
    };
    EXPECT_EQ(count("video_zero_copy_disposition"), 4U);
    for (const auto& completion : completions) {
        const std::string line = consumer::decode_completion_json(completion);
        EXPECT_NE(line.find(stream), std::string::npos) << line;
        EXPECT_NE(line.find("\"capture_generation\":" + std::to_string(*completion.capture_generation) + ","),
                  std::string::npos)
            << line;
        EXPECT_EQ(count(identity(completion)), 1U) << identity(completion); // its one disposition
    }
    EXPECT_EQ(count("\"disposition\":\"superseded\",\"cause\":\"session_mailbox\""), 2U);
    EXPECT_EQ(count("\"cause\":\"unclaimed_at_retire\""), 2U);
}

// §9: a decode owner stuck in its teardown past the display's budget, resuming
// after the writer is gone. The run is not clean, and nothing it sends later
// reaches the writer.
TEST(ZeroCopyDisplay, AnOwnerResumingAfterTheShutdownBudgetReachesNothing) {
    auto decoder = std::make_shared<test::MockDecoder>();
    const auto value = runtime(decoder);
    std::mutex mutex;
    std::vector<std::string> written;
    auto telemetry = std::make_unique<TelemetryWriter>([&](const std::string& line) {
        const std::lock_guard lock{mutex};
        written.push_back(line);
        return true;
    });
    telemetry->set_completion_record("{\"event\":\"telemetry_complete\"}");
    const auto producers = std::make_shared<ProducerEndpoint>(*telemetry);
    SessionHooks hooks;
    hooks.on_event = [producers](std::string line) { producers->enqueue(std::move(line)); };
    consumer::gpu::ZeroCopyTiming timing;
    timing.call_limit = 20s; // the call is slow, not yet a watchdog stall
    timing.teardown = 300ms;
    consumer::DecodeConfig config;
    config.caps = protocol::VideoProfile{1280, 720, 30};
    unsigned frames = 0;
    config.on_frame = [&](const consumer::DecodedFrame&) { ++frames; };
    config.on_completion = [producers](const consumer::DecodeCompletion& completion) {
        producers->enqueue(consumer::decode_completion_json(completion));
    };
    auto opened = decode_sessions(value, hooks, timing)(config);
    ASSERT_TRUE(opened.has_value());
    auto session = std::move(opened.value());
    std::uint64_t frame = 0;
    for (const auto& payload : {idr(), std::vector<std::uint8_t>{0, 0, 0, 1, 0x41, 0x9a, 0x21, 0x40}}) {
        ipc::VideoAccessUnit unit;
        unit.frame = ++frame;
        unit.sequence = frame;
        unit.timestamp_ns = frame * 1000;
        unit.payload = payload;
        ASSERT_TRUE(session->submit(unit).has_value());
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (frames == 0 && std::chrono::steady_clock::now() < deadline) {
        ASSERT_TRUE(session->pump(core::Milliseconds{5}).has_value());
    }
    ASSERT_EQ(frames, 1U);
    decoder->block(VIDIOC_STREAMOFF); // the decoder's close
    session->close();
    ASSERT_TRUE(decoder->wait_blocked());
    EXPECT_FALSE(value.state->restart_required());
    EXPECT_TRUE(settle_decoder_owners(*value.state, *producers, *telemetry, 100ms));
    EXPECT_TRUE(telemetry->close());
    const std::size_t before = [&] {
        const std::lock_guard lock{mutex};
        return written.size();
    }();
    EXPECT_EQ(telemetry->undelivered(), 0U);
    {
        const std::lock_guard lock{mutex};
        for (const auto& line : written) {
            EXPECT_EQ(line.find("telemetry_complete"), std::string::npos) << line;
        }
        ASSERT_FALSE(written.empty());
        EXPECT_NE(written.back().find("decoder_owner_outstanding"), std::string::npos) << written.back();
    }
    const std::size_t refused = producers->refused();
    telemetry.reset(); // display_main returns
    decoder->release();
    EXPECT_EQ(value.state->join_retired(10s), 0U);
    EXPECT_GT(producers->refused(), refused); // it did try
    const std::lock_guard lock{mutex};
    EXPECT_EQ(written.size(), before);
}

TEST(ZeroCopyDisplay, AHealthyShutdownKeepsItsCompletionRecord) {
    auto state = std::make_shared<consumer::gpu::GpuPathState>();
    std::mutex mutex;
    std::vector<std::string> written;
    TelemetryWriter telemetry([&](const std::string& line) {
        const std::lock_guard lock{mutex};
        written.push_back(line);
        return true;
    });
    telemetry.set_completion_record("{\"event\":\"telemetry_complete\"}");
    ProducerEndpoint producers{telemetry};
    EXPECT_FALSE(settle_decoder_owners(*state, producers, telemetry, 100ms));
    EXPECT_TRUE(telemetry.close());
    const std::lock_guard lock{mutex};
    ASSERT_EQ(written.size(), 1U);
    EXPECT_NE(written.front().find("telemetry_complete"), std::string::npos);
}

// Review of #366 round 4: a live switch away from zero copy, where the old
// session's close() returns while the presenter still holds a lease, and its
// owner's free is refused only after that. The new decoder's success report
// waits while the owner retires, then the latch makes it a restart: the
// receiver never sees the switch applied, and the display exits for a restart.
TEST(ZeroCopyDisplay, AHandoffWaitsForTheOldOwnerAndADelayedRefusedFreeRestarts) {
    auto decoder = std::make_shared<test::MockDecoder>(test::MockKnobs{.refuse_free = true});
    const auto value = runtime(decoder);
    std::vector<consumer::DecodedFrame> frames;
    consumer::DecodeConfig config;
    config.caps = protocol::VideoProfile{1280, 720, 30};
    config.on_frame = [&](const consumer::DecodedFrame& frame) { frames.push_back(frame); };
    auto opened = decode_sessions(value, SessionHooks{}, consumer::gpu::ZeroCopyTiming{})(config);
    ASSERT_TRUE(opened.has_value());
    auto old_session = std::move(opened.value());
    std::uint64_t frame = 0;
    for (const auto& payload : {idr(), std::vector<std::uint8_t>{0, 0, 0, 1, 0x41, 0x9a, 0x21, 0x40}}) {
        ipc::VideoAccessUnit unit;
        unit.frame = ++frame;
        unit.sequence = frame;
        unit.timestamp_ns = frame * 1000;
        unit.payload = payload;
        ASSERT_TRUE(old_session->submit(unit).has_value());
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (frames.empty() && std::chrono::steady_clock::now() < deadline) {
        ASSERT_TRUE(old_session->pump(core::Milliseconds{5}).has_value());
    }
    ASSERT_EQ(frames.size(), 1U); // the presenter holds its lease

    // The new decoder is open and its success is queued; then the old closes.
    constexpr std::uint64_t kProjection = 9;
    VideoPathReportQueue reports;
    ASSERT_TRUE(reports.update(kProjection, "nvdec_cpu", ""));
    const auto closing = std::chrono::steady_clock::now();
    old_session->close();
    EXPECT_LT(std::chrono::steady_clock::now() - closing, 500ms);
    EXPECT_FALSE(value.state->restart_required()); // a synchronous check passes

    std::vector<std::string> sent;
    const auto flush = [&] {
        static_cast<void>(reports.flush(kProjection, VideoPathReportQueue::Clock::now,
                                        [&](std::uint64_t, std::string_view path, std::string_view cause) {
                                            sent.push_back(std::string{path} + "/" + std::string{cause});
                                            return core::Result<void>{};
                                        }));
    };
    DecoderPathWatch watch{*value.state, 1600ms};
    int exit_code = 0;
    const auto turn = [&] {
        switch (watch.tick(std::chrono::steady_clock::now())) {
        case DecoderPathTick::report: flush(); return true;
        case DecoderPathTick::hold: return false;
        case DecoderPathTick::restart:
            static_cast<void>(reports.update(kProjection, "", "restart_required"));
            flush();
            exit_code = kRestartRequiredExit;
            return true;
        }
        return true;
    };
    for (int pass = 0; pass < 5; ++pass) {
        EXPECT_FALSE(turn()) << pass; // the switch stays applying
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_TRUE(sent.empty());

    frames.clear(); // the presenter retires; the owner's free is then refused
    const auto settle = std::chrono::steady_clock::now() + 5s;
    while (!turn() && std::chrono::steady_clock::now() < settle) {
        std::this_thread::sleep_for(2ms);
    }
    EXPECT_TRUE(value.state->restart_required());
    EXPECT_EQ(watch.cause(), "gpu_path_restart_required");
    EXPECT_EQ(exit_code, kRestartRequiredExit);
    EXPECT_EQ(sent, std::vector<std::string>{"/restart_required"});
    EXPECT_EQ(decoder->closes(), 0U); // its unsafe resources are kept
    decoder->release();
}

// The watch's own bound: an owner that never finishes is a restart, not an
// endless hold.
TEST(ZeroCopyDisplay, AnOwnerOutlivingTheWatchBoundIsARestart) {
    auto state = std::make_shared<consumer::gpu::GpuPathState>();
    std::promise<void> release;
    auto released = release.get_future().share();
    std::thread owner{[released] { released.wait(); }};
    state->adopt(std::move(owner), [released](std::chrono::steady_clock::time_point until) {
        return released.wait_until(until) == std::future_status::ready;
    });
    DecoderPathWatch watch{*state, 50ms};
    const auto start = std::chrono::steady_clock::now();
    EXPECT_EQ(watch.tick(start), DecoderPathTick::hold);
    EXPECT_EQ(watch.tick(start + 49ms), DecoderPathTick::hold);
    EXPECT_EQ(watch.tick(start + 50ms), DecoderPathTick::restart);
    EXPECT_EQ(watch.cause(), "decoder_owner_outstanding");
    EXPECT_TRUE(state->restart_required());
    release.set_value();
    EXPECT_EQ(state->join_retired(5s), 0U);
}

TEST(ZeroCopyDisplay, AnUnlistedLayoutIsRefusedAtOpen) {
    auto decoder = std::make_shared<test::MockDecoder>();
    auto value = runtime(decoder);
    value.allowlist = nullptr; // the shipped one, which has no portrait class
    value.platform = test::shipped_platform();
    std::vector<std::string> events;
    SessionHooks hooks;
    hooks.on_event = [&](std::string line) { events.push_back(std::move(line)); };
    consumer::DecodeConfig config;
    config.caps = protocol::VideoProfile{720, 1280, 30};
    const auto opened = decode_sessions(value, hooks)(config);
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), ErrorCode::channel_unsupported_capability);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_NE(events[0].find("layout_unqualified (cause unknown_configuration)"), std::string::npos);
}

} // namespace
} // namespace aa::display::zero_copy
