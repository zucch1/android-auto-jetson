// SPDX-License-Identifier: GPL-3.0-or-later
// The zero-copy session against a mock stateful decoder and a fake known-frame
// checker: the §8 open sequence, the LAST-less drain (#300), publication,
// leases and credits, faults and reopens, and bounded hung calls (#297 F2).
#include "GpuFakes.hpp"
#include "MockDecoder.hpp"
#include "SpsWriter.hpp"

#include <aa/consumer/gpu/ZeroCopySession.hpp>
#include <aa/consumer/gpu/Bitstream.hpp>
#include <aa/consumer/gpu/DecoderPrewarm.hpp>

#include <gtest/gtest.h>

#include <fcntl.h>
#include <sys/stat.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <thread>

namespace aa::consumer::gpu {
namespace {

using namespace std::chrono_literals;
using protocol::VideoCodec;
using test::MockDecoder;

class FakeChecker final : public KnownFrameChecker {
public:
    KnownFrameVerdict check(const GpuFrame& frame) override {
        const std::lock_guard lock{mutex_};
        ++checks_;
        frames_.push_back(frame);
        KnownFrameVerdict verdict;
        verdict.imported = imported;
        verdict.pixels = PatternResult{1000, pass ? 0U : 500U, pass ? 1U : 200U};
        verdict.witness = ContextFinishWitness{7, true, true, retired, false};
        verdict.gpu_touched = touched;
        return verdict;
    }
    unsigned checks() const {
        const std::lock_guard lock{mutex_};
        return checks_;
    }
    GpuFrame frame() const {
        const std::lock_guard lock{mutex_};
        return frames_.back();
    }
    bool imported{true};
    bool pass{true};
    bool retired{true};
    bool touched{true};

private:
    mutable std::mutex mutex_;
    unsigned checks_{};
    std::vector<GpuFrame> frames_;
};

// The allowlist entry of the mock's 1280x720 H.264 pool. A TEST fixture.
LayoutEntry mock_entry(EntryStatus status) {
    LayoutEntry entry = test::test_entry();
    entry.min_coded_width = 801;
    entry.max_coded_width = 1280;
    entry.min_coded_height = 481;
    entry.max_coded_height = 720;
    entry.progress_reserve = 5;
    entry.status = status;
    entry.fingerprint = test::test_platform().canonical();
    return entry;
}

std::vector<std::uint8_t> idr_au() {
    const KnownIdr* idr = find_known_idr(VideoCodec::h264, 8, 1280, 720);
    return {idr->access_unit.begin(), idr->access_unit.end()};
}
std::vector<std::uint8_t> p_au() { return {0, 0, 0, 1, 0x41, 0x9a, 0x21, 0x40}; }

// Another configuration of the same size: the first access unit of the 720p
// baseline fixture (its own SPS).
std::vector<std::uint8_t> other_idr_au() {
    std::ifstream stream{AA_GPU_TEST_FIXTURE_720P, std::ios::binary};
    const std::vector<std::uint8_t> clip{std::istreambuf_iterator<char>{stream}, std::istreambuf_iterator<char>{}};
    bool vcl = false;
    for (std::size_t at = 0; at + 4 < clip.size(); ++at) {
        if (clip[at] == 0 && clip[at + 1] == 0 && clip[at + 2] == 1) {
            const unsigned type = clip[at + 3] & 0x1fU;
            if (vcl && (type != 5 || (clip[at + 4] & 0x80U) != 0)) {
                return {clip.begin(), clip.begin() + static_cast<std::ptrdiff_t>(at > 0 && clip[at - 1] == 0 ? at - 1 : at)};
            }
            vcl = vcl || type == 5;
            at += 2;
        }
    }
    return clip;
}

struct Harness {
    std::shared_ptr<MockDecoder> decoder;
    std::shared_ptr<FakeChecker> checker = std::make_shared<FakeChecker>();
    std::shared_ptr<test::FakeFences> fences = std::make_shared<test::FakeFences>();
    std::shared_ptr<GpuPathState> state = std::make_shared<GpuPathState>();
    std::shared_ptr<DecoderPrewarm> prewarm;
    std::mutex mutex;
    std::vector<ZeroCopyPicture> pictures; // delivered and still held
    std::vector<std::uint64_t> seen;       // every delivered frame id
    bool release_delivered{};
    std::vector<std::uint64_t> detached; // generations the session retired
    std::vector<std::string> events;
    std::uint64_t next_frame{1};
    VideoCodec codec{VideoCodec::h264};
    std::unique_ptr<ZeroCopySession> session;

    explicit Harness(test::MockKnobs knobs = {}) : decoder(std::make_shared<MockDecoder>(knobs)) {}
    ~Harness() {
        decoder->release();
        {
            const std::lock_guard lock{mutex};
            pictures.clear();
        }
        session.reset();
        EXPECT_EQ(state->join_retired(10s), 0U);
    }

    ZeroCopyRuntime runtime(EntryStatus status = EntryStatus::approved) {
        ZeroCopyRuntime runtime;
        runtime.device = decoder;
        runtime.device_path = "/dev/null"; // the existence check only
        runtime.checker = checker;
        runtime.fences = fences;
        runtime.platform = test::test_platform();
        LayoutEntry entry = mock_entry(status);
        entry.codec = codec;
        runtime.allowlist = std::make_shared<LayoutAllowlist>(std::vector<LayoutEntry>{entry});
        runtime.state = state;
        runtime.prewarm = prewarm;
        return runtime;
    }
    ZeroCopyConfig config() {
        ZeroCopyConfig config;
        config.caps = protocol::VideoProfile{1280, 720, 30, codec};
        config.on_picture = [this](const ZeroCopyPicture& picture) {
            const std::lock_guard lock{mutex};
            seen.push_back(picture.frame);
            if (!release_delivered) {
                pictures.push_back(picture);
            }
        };
        config.on_event = [this](std::string line) {
            const std::lock_guard lock{mutex};
            events.push_back(std::move(line));
        };
        config.timing.drain_idle = 30ms;
        config.on_detach = [this](std::uint64_t generation) {
            const std::lock_guard lock{mutex};
            detached.push_back(generation);
        };
        return config;
    }
    void open(ZeroCopyConfig configuration) {
        auto opened = ZeroCopySession::open(runtime(), std::move(configuration));
        ASSERT_TRUE(opened.has_value()) << to_string(opened.error().code());
        session = std::move(opened.value());
    }
    void open() { open(config()); }

    core::Result<void> submit(std::vector<std::uint8_t> data) {
        ipc::VideoAccessUnit unit;
        unit.frame = next_frame;
        unit.sequence = next_frame * 10;
        unit.timestamp_ns = next_frame * 33'000'000;
        unit.payload = std::move(data);
        auto result = session->submit(unit);
        if (result.has_value()) {
            ++next_frame;
        }
        return result;
    }
    std::optional<FrameLease> take_first() {
        const std::lock_guard lock{mutex};
        std::optional<FrameLease> lease = pictures.front().slot->take();
        pictures.clear();
        return lease;
    }
    std::size_t delivered() {
        const std::lock_guard lock{mutex};
        return pictures.size();
    }
    std::vector<std::uint64_t> frames() {
        const std::lock_guard lock{mutex};
        return seen;
    }
    // Pumps until `done`, collecting errors; false on timeout.
    template<class Done>
    bool pump_until(Done done, std::chrono::milliseconds budget = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto pumped = session->pump(core::Milliseconds{5});
            if (!pumped.has_value()) {
                errors.push_back(pumped.error().code());
                if (pumped.error().code() != ErrorCode::ipc_consumer_rejected) {
                    return done();
                }
            }
            if (done()) {
                return true;
            }
        }
        return false;
    }
    // Releases every delivered lease without GPU use.
    void drop_pictures() {
        std::vector<ZeroCopyPicture> taken;
        const std::lock_guard lock{mutex};
        taken.swap(pictures);
    }
    // Waits without pumping: the caller takes nothing.
    template<class Done>
    static bool wait_until(Done done, std::chrono::milliseconds budget = 5s) {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (!done()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }
    bool saw_event(const std::string& text) {
        const std::lock_guard lock{mutex};
        for (const auto& line : events) {
            if (line.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
    std::vector<ErrorCode> errors;
};

TEST(DecoderPrewarm, OnlyAnOptedInRuntimeWarmsBeforeTheFirstAccessUnit) {
    Harness unconfigured;
    unconfigured.open();
    ASSERT_TRUE(unconfigured.session);
    unconfigured.session->close();
    EXPECT_EQ(unconfigured.decoder->opens(), 0U);

    Harness opted_in;
    opted_in.prewarm = std::make_shared<DecoderPrewarm>(opted_in.decoder, opted_in.runtime().device_path);
    ASSERT_TRUE(opted_in.prewarm->start(DecoderPrewarm::Trigger::startup));
    ASSERT_TRUE(Harness::wait_until([&] { return opted_in.decoder->closes() == 1; }));
    EXPECT_EQ(opted_in.decoder->ioctls(), 1U); // QUERYCAP only

    // Once the startup attempt finishes, a session can try again.
    ASSERT_TRUE(Harness::wait_until([&] { return opted_in.prewarm->start(DecoderPrewarm::Trigger::session); }));
    ASSERT_TRUE(Harness::wait_until([&] { return opted_in.decoder->closes() == 2; }));
    EXPECT_EQ(opted_in.decoder->ioctls(), 2U);
}

TEST(DecoderPrewarm, SessionStartAttemptsAWarmupAndIgnoresItsFailure) {
    Harness harness{test::MockKnobs{.fail_querycap = true}};
    harness.prewarm = std::make_shared<DecoderPrewarm>(harness.decoder, harness.runtime().device_path);
    harness.open();
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(Harness::wait_until([&] { return harness.decoder->closes() == 1; }));
    EXPECT_EQ(harness.decoder->ioctls(), 1U);
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    ASSERT_TRUE(harness.submit(p_au()).has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() != 0; }));
    EXPECT_EQ(harness.session->report().faults, 0U);
    EXPECT_FALSE(harness.state->restart_required());
    EXPECT_FALSE(harness.prewarm->start(DecoderPrewarm::Trigger::session));
}

TEST(DecoderPrewarm, WaitsForWarmupBeforeStartingTheOpenDeadline) {
    Harness harness;
    harness.prewarm = std::make_shared<DecoderPrewarm>(harness.decoder, harness.runtime().device_path);
    harness.decoder->block_open();
    ASSERT_TRUE(harness.prewarm->start(DecoderPrewarm::Trigger::startup));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    EXPECT_FALSE(harness.prewarm->start(DecoderPrewarm::Trigger::session));
    auto config = harness.config();
    config.timing.open_deadline = 300ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    ASSERT_TRUE(harness.submit(p_au()).has_value());
    // Hold pre-warm past the test's open deadline. Neither the real open nor
    // its deadline has started.
    EXPECT_FALSE(Harness::wait_until([&] { return harness.decoder->opens() != 0; }, 400ms));
    harness.decoder->release();
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() != 0; }));
    EXPECT_EQ(harness.decoder->opens(), 2U);
    EXPECT_EQ(harness.decoder->closes(), 1U);
    EXPECT_TRUE(harness.saw_event("\"event\":\"gpu_decoder_prewarm_wait\",\"result\":\"finished\""));
    EXPECT_EQ(harness.session->report().faults, 0U);
    EXPECT_FALSE(harness.state->restart_required());
}

TEST(DecoderPrewarm, AStuckWorkerDelaysOnlyTheFirstQualifiedOpen) {
    Harness harness;
    constexpr auto wait_limit = 500ms;
    harness.prewarm = std::make_shared<DecoderPrewarm>(harness.decoder, harness.runtime().device_path, wait_limit);
    harness.decoder->block_open();
    ASSERT_TRUE(harness.prewarm->start(DecoderPrewarm::Trigger::startup));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    harness.open();
    ASSERT_TRUE(harness.session);
    const auto started = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    ASSERT_TRUE(harness.submit(p_au()).has_value());
    ASSERT_TRUE(Harness::wait_until([&] { return harness.decoder->opens() == 1; }));
    EXPECT_GE(std::chrono::steady_clock::now() - started, wait_limit);
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() != 0; }));
    EXPECT_TRUE(harness.saw_event("\"event\":\"gpu_decoder_prewarm_wait\",\"result\":\"timed_out\""));
    EXPECT_EQ(harness.decoder->opens(), 1U); // the real open only
    EXPECT_EQ(harness.decoder->closes(), 0U);
    EXPECT_EQ(harness.session->report().faults, 0U);
    EXPECT_FALSE(harness.state->restart_required());

    harness.drop_pictures();
    harness.session.reset();
    ASSERT_EQ(harness.state->join_retired(5s), 0U);
    ASSERT_EQ(harness.decoder->closes(), 1U);
    harness.open();
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    ASSERT_TRUE(harness.submit(p_au()).has_value());
    EXPECT_TRUE(Harness::wait_until([&] { return harness.decoder->opens() == 2; }, wait_limit / 2));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() != 0; }));
    EXPECT_TRUE(harness.saw_event("\"event\":\"gpu_decoder_prewarm_wait\",\"result\":\"skipped_stuck_prewarm\""));
    EXPECT_EQ(DecoderPrewarm::Opening{harness.prewarm.get()}.wait({}), DecoderPrewarm::Wait::none);
}

TEST(DecoderPrewarm, EosBoundsTheWaitAndAccountsForTheHeldIdr) {
    Harness harness;
    harness.prewarm = std::make_shared<DecoderPrewarm>(harness.decoder, harness.runtime().device_path);
    harness.decoder->block_open();
    ASSERT_TRUE(harness.prewarm->start(DecoderPrewarm::Trigger::startup));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    auto config = harness.config();
    constexpr auto drain_limit = 150ms;
    config.timing.drain_deadline = drain_limit;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    EXPECT_FALSE(Harness::wait_until([&] { return harness.decoder->opens() != 0; }, 75ms));

    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }, drain_limit + 150ms));
    EXPECT_EQ(harness.session->report().lost_eos, 1U);
    EXPECT_EQ(harness.session->report().last_refusal, "drain_incomplete");
    EXPECT_EQ(harness.session->report().end_drain_basis, DrainBasis::none);
    EXPECT_TRUE(harness.saw_event("\"result\":\"eos_deadline\""));
    EXPECT_FALSE(harness.saw_event("\"result\":\"timed_out\""));
    EXPECT_EQ(harness.decoder->opens(), 0U);
}

TEST(DecoderPrewarm, EosDoesNotMakeTheNextSessionSkipTheWait) {
    Harness harness;
    harness.prewarm = std::make_shared<DecoderPrewarm>(harness.decoder, harness.runtime().device_path);
    harness.decoder->block_open();
    ASSERT_TRUE(harness.prewarm->start(DecoderPrewarm::Trigger::startup));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    auto config = harness.config();
    config.timing.drain_deadline = 75ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }, 400ms));
    ASSERT_TRUE(harness.saw_event("\"result\":\"eos_deadline\""));
    harness.session.reset();

    harness.open();
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    ASSERT_TRUE(harness.submit(p_au()).has_value());
    EXPECT_FALSE(Harness::wait_until([&] { return harness.decoder->opens() != 0; }, 100ms));
    harness.decoder->release();
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() != 0; }));
    EXPECT_TRUE(harness.saw_event("\"event\":\"gpu_decoder_prewarm_wait\",\"result\":\"finished\""));
    EXPECT_FALSE(harness.saw_event("\"result\":\"skipped_stuck_prewarm\""));
}

TEST(DecoderPrewarm, ARefusedAccessUnitCancelsTheWaitAndPreventsTheRealOpen) {
    Harness harness;
    harness.prewarm = std::make_shared<DecoderPrewarm>(harness.decoder, harness.runtime().device_path);
    harness.decoder->block_open();
    ASSERT_TRUE(harness.prewarm->start(DecoderPrewarm::Trigger::startup));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    harness.open();
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    EXPECT_FALSE(Harness::wait_until([&] { return harness.decoder->opens() != 0; }, 100ms));

    const auto refused = harness.submit({0, 0, 1, 0x67, 0x42}); // truncated SPS
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code(), ErrorCode::codec_unsupported);
    ASSERT_TRUE(Harness::wait_until([&] {
        return harness.saw_event("\"event\":\"gpu_decoder_prewarm_wait\",\"result\":\"cancelled\"");
    }, 300ms));
    EXPECT_EQ(harness.decoder->opens(), 0U);
    harness.decoder->release();
    ASSERT_TRUE(Harness::wait_until([&] { return harness.decoder->closes() == 1; }));
    EXPECT_FALSE(Harness::wait_until([&] { return harness.decoder->opens() > 1; }, 100ms));
    EXPECT_EQ(harness.session->report().worker_fault, ErrorCode::codec_unsupported);
    EXPECT_FALSE(harness.state->restart_required());
}

TEST(DecoderPrewarm, ShutdownCancelsTheWaitAndCanLeaveABlockedOpenBehind) {
    Harness harness;
    harness.prewarm = std::make_shared<DecoderPrewarm>(harness.decoder, harness.runtime().device_path);
    harness.decoder->block_open();
    ASSERT_TRUE(harness.prewarm->start(DecoderPrewarm::Trigger::startup));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    auto config = harness.config();
    config.timing.teardown = 200ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    EXPECT_FALSE(Harness::wait_until([&] { return harness.decoder->opens() != 0; }, 100ms));
    auto shutdown = std::async(std::launch::async,
                               [session = std::move(harness.session), prewarm = std::move(harness.prewarm)]() mutable {
        session.reset();
        prewarm.reset();
    });
    EXPECT_EQ(shutdown.wait_for(500ms), std::future_status::ready);
    EXPECT_FALSE(harness.state->restart_required());
    EXPECT_EQ(harness.decoder->opens(), 0U);
    EXPECT_EQ(harness.decoder->closes(), 0U);
    harness.decoder->release();
    shutdown.get();
    EXPECT_TRUE(Harness::wait_until([&] { return harness.decoder->closes() == 1; }));
}

TEST(DecoderPrewarm, ClosingTheDecoderLetsTheNextSessionPrewarm) {
    Harness harness;
    harness.prewarm = std::make_shared<DecoderPrewarm>(harness.decoder, harness.runtime().device_path);
    harness.open();
    ASSERT_TRUE(harness.session);
    ASSERT_TRUE(Harness::wait_until([&] { return harness.decoder->closes() == 1; }));
    ASSERT_TRUE(harness.submit(idr_au()).has_value());
    ASSERT_TRUE(harness.submit(p_au()).has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() != 0; }));
    EXPECT_FALSE(harness.prewarm->start(DecoderPrewarm::Trigger::session));
    harness.drop_pictures();
    harness.session.reset();
    ASSERT_EQ(harness.state->join_retired(5s), 0U);
    ASSERT_EQ(harness.decoder->closes(), 2U);

    harness.open();
    ASSERT_TRUE(Harness::wait_until([&] { return harness.decoder->closes() == 3; }));
    EXPECT_EQ(harness.decoder->opens(), 3U);
}

TEST(DecoderPrewarm, AFailedRealOpenDoesNotPreventAnotherWarmup) {
    auto decoder = std::make_shared<MockDecoder>(test::MockKnobs{.fail_open = true});
    DecoderPrewarm prewarm{decoder, "/dev/null"};
    const int result = prewarm.open("/dev/null", O_RDWR);
    const int error = errno;
    EXPECT_EQ(result, -1);
    EXPECT_EQ(error, EIO);
    ASSERT_TRUE(prewarm.start(DecoderPrewarm::Trigger::session));
    EXPECT_TRUE(Harness::wait_until([&] { return decoder->opens() == 2; }));
}

TEST(DecoderPrewarm, AFailedRealCloseDoesNotPreventAnotherWarmup) {
    auto decoder = std::make_shared<MockDecoder>(test::MockKnobs{.fail_close = true});
    DecoderPrewarm prewarm{decoder, "/dev/null"};
    const int fd = prewarm.open("/dev/null", O_RDWR);
    ASSERT_GE(fd, 0);
    const int result = prewarm.close(fd);
    const int error = errno;
    EXPECT_EQ(result, -1);
    EXPECT_EQ(error, EIO);
    ASSERT_TRUE(prewarm.start(DecoderPrewarm::Trigger::session));
    EXPECT_TRUE(Harness::wait_until([&] { return decoder->closes() == 2; }));
}

TEST(ZeroCopyAdmission, RefusalsAreTypedAndOnlyTheHarnessTakesProvisionalEntries) {
    Harness harness;
    const protocol::VideoProfile caps{1280, 720, 30};
    auto runtime = harness.runtime();
    runtime.allowlist = nullptr; // the shipped allowlist, which names another platform
    EXPECT_EQ(check_zero_copy(runtime, caps), (Refusal{GpuRefusal::layout_unqualified, "platform_unlisted"}));
    Refusal refused;
    const auto opened = ZeroCopySession::open(runtime, harness.config(), &refused);
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), ErrorCode::channel_unsupported_capability);
    EXPECT_EQ(refused.cause, "platform_unlisted");

    runtime = harness.runtime(EntryStatus::provisional);
    EXPECT_EQ(check_zero_copy(runtime, caps), (Refusal{GpuRefusal::layout_unqualified, "entry_not_approved"}));
    runtime.admission = OpenAdmission::qualification_harness;
    EXPECT_FALSE(check_zero_copy(runtime, caps));
    EXPECT_FALSE(check_zero_copy(harness.runtime(), caps));

    auto missing = harness.runtime();
    missing.device_path = "/nonexistent/v4l2";
    EXPECT_EQ(check_zero_copy(missing, caps), (Refusal{GpuRefusal::runtime_missing, "decoder_device"}));
    missing = harness.runtime();
    missing.platform.egl_vendor.clear();
    EXPECT_EQ(check_zero_copy(missing, caps), (Refusal{GpuRefusal::runtime_missing, "egl"}));
    missing = harness.runtime();
    missing.checker = nullptr;
    EXPECT_EQ(check_zero_copy(missing, caps), (Refusal{GpuRefusal::runtime_missing, "egl_known_frame_checker"}));
    EXPECT_EQ(check_zero_copy(harness.runtime(), protocol::VideoProfile{1280, 720, 30, VideoCodec::vp9}),
              (Refusal{GpuRefusal::codec_unsupported, "codec"}));
}

// The shipped, owner-approved entries (#85): a production open on their exact
// platform takes an approved class, and refuses a changed fingerprint or a
// class the owner did not approve.
TEST(ZeroCopyAdmission, AProductionOpenTakesAShippedApprovedClassOnItsPlatformOnly) {
    Harness harness;
    harness.release_delivered = true;
    auto runtime = harness.runtime();
    runtime.allowlist = nullptr; // LayoutAllowlist::shipped()
    runtime.platform = test::shipped_platform();
    ASSERT_EQ(runtime.admission, OpenAdmission::production);
    const protocol::VideoProfile caps{1280, 720, 30};
    EXPECT_FALSE(check_zero_copy(runtime, caps));
    EXPECT_FALSE(check_zero_copy(runtime, protocol::VideoProfile{1920, 1080, 30, VideoCodec::h265}));
    EXPECT_FALSE(check_zero_copy(runtime, protocol::VideoProfile{800, 480, 30}));
    EXPECT_EQ(check_zero_copy(runtime, protocol::VideoProfile{720, 1280, 30}),
              (Refusal{GpuRefusal::layout_unqualified, "unknown_configuration"}));
    auto changed = runtime;
    changed.platform.kernel_release = "6.8.12-1030-tegra";
    EXPECT_EQ(check_zero_copy(changed, caps), (Refusal{GpuRefusal::layout_unqualified, "fingerprint_changed"}));
    changed = runtime;
    changed.platform.packages.emplace_back("libv4l-0", "1.26.1");
    EXPECT_EQ(check_zero_copy(changed, caps), (Refusal{GpuRefusal::layout_unqualified, "fingerprint_changed"}));
    changed = runtime; // an Orin NX on the same software
    changed.platform.module = "nvidia,p3768-0000+p3767-0000";
    EXPECT_EQ(check_zero_copy(changed, caps), (Refusal{GpuRefusal::layout_unqualified, "fingerprint_changed"}));
    changed = runtime;
    changed.platform.decoder_library_digest = "fnv1a64:0c5c49c53c25f13a:1092504";
    EXPECT_EQ(check_zero_copy(changed, caps), (Refusal{GpuRefusal::layout_unqualified, "fingerprint_changed"}));

    // The whole open: pool check, known frame and pictures, with production
    // admission against the mock's 1280x720 pool (the measured layout).
    auto opened = ZeroCopySession::open(runtime, harness.config());
    ASSERT_TRUE(opened.has_value()) << to_string(opened.error().code());
    harness.session = std::move(opened.value());
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty() && harness.frames().back() == 2; }));
    const ZeroCopyReport report = harness.session->report();
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_EQ(report.opens, 1U);
}

TEST(ZeroCopySession, OpensThroughTheQualifiedSequenceDrainsWithoutLastAndNeverPublishesTheKnownFrame) {
    Harness harness;
    harness.release_delivered = true; // an unused lease goes straight back
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(harness.submit(p_au()));
    }
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    ASSERT_TRUE(harness.pump_until([&] { return harness.frames().size() >= 1 && harness.frames().back() == 6; }));
    const ZeroCopyReport report = harness.session->report();
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_EQ(report.opens, 1U);
    EXPECT_EQ(report.pictures_published, 6U);
    EXPECT_EQ(report.pictures_published, report.pictures_delivered + report.superseded + report.dropped_credits);
    EXPECT_EQ(report.lost_eos, 0U);
    EXPECT_EQ(report.open_drain_basis, DrainBasis::all_pictures_then_idle_without_last);
    EXPECT_EQ(report.end_drain_basis, DrainBasis::all_pictures_then_idle_without_last);
    EXPECT_EQ(report.min_capture_buffers, 5U);
    EXPECT_EQ(report.granted_capture_buffers, 9U);
    EXPECT_EQ(harness.checker->checks(), 1U);
    EXPECT_EQ(harness.checker->frame().modifier, mock_entry(EntryStatus::approved).modifier);
    EXPECT_EQ(harness.checker->frame().planes[1].offset, 983040U);
    EXPECT_EQ(harness.decoder->capture_reqbufs(), 1U); // §8 step 3: no REQBUFS on restart
    EXPECT_EQ(harness.decoder->restarts(), 1U);
    EXPECT_EQ(harness.decoder->flushes(), 2U); // the known IDR's drain and the end of stream
    for (const auto frame : harness.frames()) {
        EXPECT_GE(frame, 1U);
        EXPECT_LE(frame, 6U);
    }
    EXPECT_TRUE(harness.saw_event("\"result\":\"armed\""));
    EXPECT_TRUE(harness.saw_event("\"drain_basis\":\"all_expected_pictures_then_idle_without_last\""));
    harness.drop_pictures();
    ASSERT_TRUE(harness.pump_until([&] { return harness.saw_event("gpu_pool_reclaimed"); }));
    harness.session->close();
    EXPECT_EQ(harness.decoder->closes(), harness.decoder->opens());
    EXPECT_FALSE(harness.state->restart_required());
}

std::size_t open_fds() {
    std::size_t count = 0;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator{"/proc/self/fd"}) {
        ++count;
    }
    return count;
}

// #354: NVIDIA's libv4l2 answers EXPBUF with its own fd and closes it only
// when REQBUFS(0) frees the buffers. The session closed those fds itself and
// never freed the buffers, so the library still knew them by numbers that
// nvvidconv's buffers got next (decode_failed after a switch to nvdec_cpu).
// Whoever owns the exports, a session frees the buffers and closes exactly
// what it opened.
TEST(ZeroCopySession, ClosesOnlyItsOwnExportsWhenTheLibraryKeepsItsFds354) {
    for (const bool library : {false, true}) {
        SCOPED_TRACE(library);
        const auto before = open_fds();
        {
            Harness harness{test::MockKnobs{.library_owned_exports = library}};
            harness.release_delivered = true;
            harness.open();
            ASSERT_TRUE(harness.submit(idr_au()));
            for (int i = 0; i < 5; ++i) {
                ASSERT_TRUE(harness.submit(p_au()));
            }
            ASSERT_TRUE(harness.session->end_of_stream().has_value());
            ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
            ASSERT_TRUE(
                harness.pump_until([&] { return harness.frames().size() >= 1 && harness.frames().back() == 6; }));
            EXPECT_FALSE(harness.session->report().worker_fault) << harness.session->report().last_refusal;
            harness.drop_pictures();
            ASSERT_TRUE(harness.pump_until([&] { return harness.saw_event("gpu_pool_reclaimed"); }));
            harness.session->close();
            EXPECT_EQ(harness.decoder->closes(), harness.decoder->opens());
            EXPECT_EQ(harness.decoder->library_fds_lost(), 0U);
            EXPECT_EQ(harness.decoder->library_fds_leaked(), 0U);
        }
        EXPECT_EQ(open_fds(), before);
    }
}

// Review of #366: a free the library refused leaves its buffers and fds, so the
// session never counts the pool as reclaimed.
TEST(ZeroCopySession, ARefusedFreeLeavesThePoolUnresolved) {
    Harness harness{test::MockKnobs{.library_owned_exports = true, .refuse_free = true}};
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    harness.drop_pictures();
    ASSERT_TRUE(harness.pump_until([&] { return harness.saw_event("gpu_pool_unresolved"); }));
    EXPECT_FALSE(harness.saw_event("gpu_pool_reclaimed"));
    EXPECT_EQ(harness.decoder->closes(), 0U);
    EXPECT_EQ(harness.decoder->library_fds_lost(), 0U);
    harness.session->close();
}

// Review of #366 round 2: an open that fails and cannot tear its decoder down
// (the ownership probe fails twice, or the library refuses the free) keeps the
// node and buffers for good, so it latches a process restart: later sessions
// open nothing until then.
TEST(ZeroCopySession, AFailedOpenThatCannotTearDownLatchesARestart) {
    const std::vector<std::pair<const char*, test::MockKnobs>> faults{
        {"probe", test::MockKnobs{.library_owned_exports = true, .fail_expbuf = {2, 3}}},
        // EXPBUF of OUTPUT 1 fails the open; its free is then refused.
        {"free", test::MockKnobs{.fail_expbuf = {3}, .refuse_free = true}},
    };
    for (const auto& [name, knobs] : faults) {
        SCOPED_TRACE(name);
        Harness harness{knobs};
        harness.open();
        ASSERT_TRUE(harness.submit(idr_au()));
        ASSERT_TRUE(harness.pump_until([&] { return harness.saw_event("gpu_pool_unresolved"); }));
        EXPECT_TRUE(harness.saw_event("decoder_teardown_unresolved"));
        EXPECT_TRUE(harness.state->restart_required());
        EXPECT_EQ(harness.session->report().opens, 0U);
        EXPECT_EQ(harness.decoder->opens(), 1U);
        EXPECT_EQ(harness.decoder->closes(), 0U);
        EXPECT_EQ(harness.decoder->library_fds_lost(), 0U);
        harness.session->close();
        for (int session = 0; session < 2; ++session) {
            Refusal refused;
            const auto again = ZeroCopySession::open(harness.runtime(), harness.config(), &refused);
            ASSERT_FALSE(again.has_value()) << session;
            EXPECT_EQ(again.error().code(), ErrorCode::restart_required);
            EXPECT_EQ(refused.cause, "restart_pending");
        }
        EXPECT_EQ(harness.decoder->opens(), 1U);
    }
}

// Review of #366 round 3: a transient open failure (validation_timeout) whose
// cleanup is refused (REQBUFS(0)) is terminal, so the next IDR opens nothing.
TEST(ZeroCopySession, ATransientOpenFaultWithARefusedFreeIsTerminal) {
    Harness harness{test::MockKnobs{.refuse_free = true, .no_source_change = true}};
    auto config = harness.config();
    config.timing.open_deadline = 300ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.saw_event("gpu_pool_unresolved"); }));
    EXPECT_TRUE(harness.state->restart_required());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    const auto report = harness.session->report();
    EXPECT_EQ(report.last_refusal.rfind("restart_required (cause decoder_teardown_unresolved:", 0), 0U)
        << report.last_refusal;
    // A second IDR on the same session: refused, and no second device open.
    const auto again = harness.submit(idr_au());
    if (again.has_value()) {
        static_cast<void>(harness.pump_until([] { return false; }, 500ms));
    } else {
        EXPECT_EQ(again.error().code(), ErrorCode::restart_required);
    }
    EXPECT_EQ(harness.decoder->opens(), 1U);
    EXPECT_EQ(harness.decoder->closes(), 0U);
    harness.session->close();
}

// §8 "Decoder input mode" -------------------------------------------------

// Annex-B of NALs given without start codes.
std::vector<std::uint8_t> annex_b_of(const std::vector<std::vector<std::uint8_t>>& nals) {
    std::vector<std::uint8_t> au;
    for (const auto& nal : nals) {
        au.insert(au.end(), {0, 0, 0, 1});
        au.insert(au.end(), nal.begin(), nal.end());
    }
    return au;
}

// The known 720p IDR with its SPS replaced by `sps` (header included).
std::vector<std::uint8_t> idr_with_sps(const std::vector<std::uint8_t>& sps) {
    const auto au = idr_au();
    const auto info = inspect_access_unit(VideoCodec::h264, au);
    std::vector<std::vector<std::uint8_t>> nals;
    for (const auto& set : info.parameter_sets) {
        nals.push_back((set.front() & 0x1fU) == 7 ? sps : set);
    }
    // The slices: everything from the first IDR slice NAL on.
    for (std::size_t at = 0; at + 3 < au.size(); ++at) {
        if (au[at] == 0 && au[at + 1] == 0 && au[at + 2] == 1 && (au[at + 3] & 0x1fU) == 5) {
            auto result = annex_b_of(nals);
            result.insert(result.end(), {0, 0, 1});
            result.insert(result.end(), au.begin() + static_cast<std::ptrdiff_t>(at + 3), au.end());
            return result;
        }
    }
    return {};
}

// A P slice of the known 720p IDR's stream (header, then filler): the slice
// header fields come from that IDR's own parameter sets.
std::vector<std::uint8_t> p_slice(std::uint32_t first_mb, std::uint32_t frame_num = 1, std::uint8_t data = 0xa5) {
    SliceContext context;
    static_cast<void>(inspect_access_unit(VideoCodec::h264, idr_au(), &context));
    const auto& sps = context.sps.begin()->second;
    EXPECT_LE(sps.poc_type, 2);
    return test::h264_slice({.first_mb = first_mb,
                             .frame_num = frame_num,
                             .poc_lsb = 2 * frame_num,
                             .pps_id = context.pps.begin()->first,
                             .frame_num_bits = sps.frame_num_bits,
                             .poc_lsb_bits = sps.poc_type == 0 ? sps.poc_lsb_bits : 0U,
                             .data = data});
}

std::string event_line(Harness& harness, const std::string& name) {
    const std::lock_guard lock{harness.mutex};
    for (auto it = harness.events.rbegin(); it != harness.events.rend(); ++it) {
        if (it->find("\"event\":\"" + name + "\"") != std::string::npos) {
            return *it;
        }
    }
    return {};
}

bool contains(const std::string& line, const std::string& text) { return line.find(text) != std::string::npos; }

TEST(ZeroCopyInputMode, WholeFramesAndNoReorderBufferBringOutEachPictureWithoutTheNextAu) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    // Nothing else is queued: the IDR's own picture comes out (no hold).
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); }));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.frames().back() == 2; }));
    const std::vector<std::pair<std::uint32_t, std::int32_t>> controls{{test::kMockCompleteFrameControl, 0},
                                                                       {test::kMockDisableDpbControl, 1}};
    EXPECT_EQ(harness.decoder->controls_set(), controls);
    const auto open = event_line(harness, "gpu_open");
    EXPECT_TRUE(contains(open, "\"complete_frames\":\"applied\"")) << open;
    EXPECT_TRUE(contains(open, "\"disable_dpb\":\"applied\"")) << open;
    EXPECT_TRUE(contains(open, "\"profile_idc\":66")) << open;
    EXPECT_TRUE(contains(open, "\"poc_type\":")) << open;
    EXPECT_TRUE(contains(open, "\"max_num_reorder\":")) << open;
    EXPECT_FALSE(harness.saw_event("gpu_decoder_control_refused"));
    const auto report = harness.session->report();
    EXPECT_EQ(report.decoder_controls_refused, 0U);
    EXPECT_FALSE(report.worker_fault);
}

TEST(ZeroCopyInputMode, ARefusedInputModeKeepsTheHoldAndIsNoFault) {
    Harness harness; // the mock refuses both controls
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().opens == 1; }));
    // Today's behaviour: the IDR's picture waits for the next access unit.
    EXPECT_FALSE(harness.pump_until([&] { return !harness.frames().empty(); }, 150ms));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); }));
    EXPECT_EQ(harness.frames().front(), 1U);
    const auto report = harness.session->report();
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_EQ(report.faults, 0U);
    EXPECT_EQ(report.opens, 1U);
    EXPECT_EQ(report.decoder_controls_refused, 2U);
    const auto open = event_line(harness, "gpu_open");
    EXPECT_TRUE(contains(open, "\"complete_frames\":\"refused\"")) << open;
    EXPECT_TRUE(contains(open, "\"disable_dpb\":\"refused\"")) << open;
    const auto refused = event_line(harness, "gpu_decoder_control_refused");
    EXPECT_TRUE(contains(refused, "\"capture_generation\":")) << refused;
    EXPECT_TRUE(harness.saw_event("\"control\":\"complete_frames\",\"errno\":22,\"input_mode\":\"held\""));
    EXPECT_TRUE(harness.saw_event("\"control\":\"disable_dpb\",\"errno\":22,\"input_mode\":\"held\""));
}

TEST(ZeroCopyInputMode, ARefusedReorderControlAloneIsPartial) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true, .refuses_dpb = true}};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); }));
    const auto report = harness.session->report();
    EXPECT_FALSE(report.worker_fault);
    EXPECT_EQ(report.decoder_controls_refused, 1U);
    EXPECT_TRUE(harness.saw_event("\"control\":\"disable_dpb\",\"errno\":22,\"input_mode\":\"partial\""));
    EXPECT_FALSE(harness.saw_event("\"control\":\"complete_frames\""));
    const auto open = event_line(harness, "gpu_open");
    EXPECT_TRUE(contains(open, "\"complete_frames\":\"applied\"")) << open;
    EXPECT_TRUE(contains(open, "\"disable_dpb\":\"refused\"")) << open;
}

TEST(ZeroCopyInputMode, AStreamThatMayReorderKeepsTheReorderBuffer) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.open();
    // Main profile, POC type 0, two pictures of reordering stated.
    const auto au = idr_with_sps(test::h264_sps({}));
    const auto info = inspect_access_unit(VideoCodec::h264, au);
    ASSERT_TRUE(info.self_configuring(VideoCodec::h264));
    ASSERT_EQ(info.dpb, DpbVerdict::may_reorder);
    ASSERT_TRUE(harness.submit(au));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); })) << harness.session->report().last_refusal;
    const std::vector<std::pair<std::uint32_t, std::int32_t>> controls{{test::kMockCompleteFrameControl, 0}};
    EXPECT_EQ(harness.decoder->controls_set(), controls);
    const auto open = event_line(harness, "gpu_open");
    EXPECT_TRUE(contains(open, "\"poc_type\":0,\"max_num_reorder\":2")) << open;
    EXPECT_TRUE(contains(open, "\"complete_frames\":\"applied\"")) << open;
    EXPECT_TRUE(contains(open, "\"disable_dpb\":\"not_requested\"")) << open;
    EXPECT_TRUE(contains(open, "\"max_references\":1,\"dpb_gate\":\"may_reorder\"")) << open;
    EXPECT_EQ(harness.session->report().decoder_controls_refused, 0U);
}

TEST(ZeroCopyInputMode, AStreamWithSeveralReferencesKeepsTheBuffer) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_with_sps(test::h264_sps({.poc_type = 2, .max_num_ref_frames = 4, .vui = false}))));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); })) << harness.session->report().last_refusal;
    const std::vector<std::pair<std::uint32_t, std::int32_t>> controls{{test::kMockCompleteFrameControl, 0}};
    EXPECT_EQ(harness.decoder->controls_set(), controls);
    const auto open = event_line(harness, "gpu_open");
    EXPECT_TRUE(contains(open, "\"max_references\":4,\"dpb_gate\":\"several_references\"")) << open;
}

// A new SPS reopens the handle, and the new one asks for its own mode: a
// stream that starts to reorder gets the decoded picture buffer back.
TEST(ZeroCopyInputMode, AChangedSpsReopensWithTheReorderBufferBackOn) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); }));
    EXPECT_TRUE(contains(event_line(harness, "gpu_open"), "\"disable_dpb\":\"applied\""));
    ASSERT_TRUE(harness.submit(idr_with_sps(test::h264_sps({}))));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().opens == 2 && harness.frames().back() == 2; }))
        << harness.session->report().last_refusal;
    const std::vector<std::pair<std::uint32_t, std::int32_t>> controls{{test::kMockCompleteFrameControl, 0},
                                                                       {test::kMockDisableDpbControl, 1},
                                                                       {test::kMockCompleteFrameControl, 0}};
    EXPECT_EQ(harness.decoder->controls_set(), controls);
    EXPECT_TRUE(contains(event_line(harness, "gpu_open"), "\"disable_dpb\":\"not_requested\""));
    EXPECT_FALSE(harness.session->report().worker_fault);
}

TEST(ZeroCopyInputMode, ARefusedCompleteFrameControlAloneKeepsTheHoldWithTheBufferOff) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true, .refuses_complete_frames = true}};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().opens == 1; }));
    EXPECT_FALSE(harness.pump_until([&] { return !harness.frames().empty(); }, 150ms)); // held
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); }));
    const auto report = harness.session->report();
    EXPECT_FALSE(report.worker_fault);
    EXPECT_EQ(report.decoder_controls_refused, 1U);
    EXPECT_TRUE(harness.saw_event("\"control\":\"complete_frames\",\"errno\":22,\"input_mode\":\"held_dpb_off\","
                                  "\"complete_frames\":\"refused\",\"disable_dpb\":\"applied\""));
    EXPECT_FALSE(harness.saw_event("\"control\":\"disable_dpb\""));
    const auto open = event_line(harness, "gpu_open");
    EXPECT_TRUE(contains(open, "\"complete_frames\":\"refused\",\"disable_dpb\":\"applied\"")) << open;
}

// §8: the open's flush may bring EOS out ahead of the SOURCE_CHANGE. The event
// still counts for that drain.
TEST(ZeroCopySession, AnEosAheadOfTheSourceChangeIsKeptForTheOpenDrain) {
    for (const bool early : {false, true}) {
        SCOPED_TRACE(early);
        Harness harness{test::MockKnobs{.accepts_input_mode = true, .eos_before_source_change = early}};
        harness.open();
        ASSERT_TRUE(harness.submit(idr_au()));
        ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); })) << harness.session->report().last_refusal;
        const auto open = event_line(harness, "gpu_open");
        EXPECT_TRUE(contains(open, "\"drain_eos_event\":1")) << open;
    }
}

// §8 "Decoder input mode": one OUTPUT buffer is one whole picture. A unit that
// is only part of one, or holds two, would decode wrong with no error flag: it
// never reaches the decoder, and the stream stops with a typed fault.
TEST(ZeroCopyInputMode, ASplitOrDoubledPictureStopsTheStreamBeforeTheDecoder) {
    const std::vector<std::uint8_t> later_slice{0, 0, 0, 1, 0x41, 0x46, 0x84, 0x40}; // first_mb_in_slice 1
    const std::vector<std::uint8_t> rest_of_a_nal{0x21, 0x40, 0x7f, 0x80};
    const std::vector<std::uint8_t> delimiter{0, 0, 0, 1, 0x09, 0xf0};
    auto two = p_au();
    two.insert(two.end(), two.begin(), two.end()); // a copy of itself
    auto delimited = p_au();
    delimited.insert(delimited.end(), delimiter.begin(), delimiter.end());
    const auto second = p_au();
    delimited.insert(delimited.end(), second.begin(), second.end());
    auto doubled_idr = idr_au();
    const auto picture = p_au();
    doubled_idr.insert(doubled_idr.end(), picture.begin(), picture.end());
    struct Case {
        const char* name;
        std::vector<std::uint8_t> unit;
        const char* cause;
        bool entry; // sent first, ahead of any open
    };
    for (const Case& each : {Case{"second part of a picture", later_slice, "access_unit:split_picture", false},
                             Case{"second part of a NAL", rest_of_a_nal, "access_unit:split_picture", false},
                             Case{"two pictures", two, "access_unit:several_pictures", false},
                             Case{"delimiter between", delimited, "access_unit:several_pictures", false},
                             Case{"two pictures at entry", doubled_idr, "access_unit:several_pictures", true}}) {
        SCOPED_TRACE(each.name);
        Harness harness{test::MockKnobs{.accepts_input_mode = true}};
        harness.release_delivered = true;
        harness.open();
        std::size_t buffers = 0;
        if (!each.entry) {
            ASSERT_TRUE(harness.submit(idr_au()));
            ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); }));
            buffers = harness.decoder->output_payloads().size();
        }
        const auto refused = harness.submit(each.unit);
        ASSERT_FALSE(refused.has_value());
        EXPECT_EQ(refused.error().code(), ErrorCode::codec_unsupported);
        const auto report = harness.session->report();
        EXPECT_EQ(report.worker_fault, ErrorCode::codec_unsupported);
        EXPECT_TRUE(contains(report.last_refusal, each.cause)) << report.last_refusal;
        EXPECT_FALSE(harness.submit(idr_au()).has_value()); // terminal
        harness.session->close();
        EXPECT_EQ(harness.decoder->output_payloads().size(), buffers);
    }
}

// Several slices of one picture in one unit are one picture.
TEST(ZeroCopyInputMode, APictureOfSeveralSlicesIsOneBuffer) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    const auto sliced = annex_b_of({p_slice(0), p_slice(1)});
    ASSERT_TRUE(harness.submit(sliced));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty() && harness.frames().back() == 2; }));
    EXPECT_EQ(harness.decoder->output_payloads().back(), sliced);
}

// Baseline arbitrary slice order: a complete picture whose slices come as
// first_mb_in_slice 40, then 0 (or 1, 0), is one picture, not a split one.
// What starts a picture is the first-slice rule of H.264 §7.4.1.2.4.
TEST(ZeroCopyInputMode, ASliceOrderThatDoesNotStartAtMacroblockZeroIsOnePicture) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    const std::vector<std::vector<std::uint8_t>> units{annex_b_of({p_slice(40, 1), p_slice(0, 1)}),
                                                       annex_b_of({p_slice(1, 2), p_slice(0, 2)}),
                                                       annex_b_of({p_slice(0, 3), p_slice(40, 3)})};
    for (const auto& unit : units) {
        ASSERT_TRUE(harness.submit(unit)) << harness.session->report().last_refusal;
    }
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty() && harness.frames().back() == 4; }));
    EXPECT_FALSE(harness.session->report().worker_fault);
    const auto payloads = harness.decoder->output_payloads();
    ASSERT_EQ(payloads.size(), units.size() + 2); // the known IDR, the IDR, the units
    EXPECT_EQ(std::vector<std::vector<std::uint8_t>>(payloads.end() - 3, payloads.end()), units);
}

// A unit the session refuses never reaches the decoder, so what it carries must
// not reach the slice context either: a PPS in a unit refused for its timestamp
// (it is not newer than the last) may not change how the next slices are read.
// POC type 0, whose slice headers carry delta_pic_order_cnt_bottom when the PPS
// says so.
TEST(ZeroCopyInputMode, ARefusedUnitsParameterSetsDoNotChangeHowLaterSlicesAreRead) {
    const auto entry = idr_with_sps(test::h264_sps({}));
    SliceContext known;
    static_cast<void>(inspect_access_unit(VideoCodec::h264, entry, &known));
    ASSERT_EQ(known.pps.size(), 1U);
    const std::uint32_t pps_id = known.pps.begin()->first;
    ASSERT_EQ(known.pps.begin()->second.sps_id, 0U); // the writer's PPS names SPS 0
    ASSERT_FALSE(known.pps.begin()->second.bottom_poc_present);
    ASSERT_EQ(known.sps.at(0).poc_type, 0U);
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(entry));
    // The same PPS ID with bottom_field_pic_order_in_frame_present_flag set,
    // under a timestamp that is not newer: refused as it is.
    ipc::VideoAccessUnit stale;
    stale.frame = 99;
    stale.sequence = 990;
    stale.timestamp_ns = 1;
    stale.payload = annex_b_of({test::h264_pps(false, pps_id, true)});
    const auto refused = harness.session->submit(stale);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code(), ErrorCode::invalid_argument);
    // A two-slice picture whose slices differ only in their data: read with the
    // refused flag, the first bits of the data would be a delta_bottom that differs.
    const auto slice = [pps_id](std::uint32_t first_mb, std::uint8_t data) {
        return test::h264_slice({.first_mb = first_mb, .frame_num = 1, .poc_lsb = 2, .pps_id = pps_id, .data = data});
    };
    const auto sliced = annex_b_of({slice(0, 0xa5), slice(1, 0x5a)});
    ASSERT_TRUE(harness.submit(sliced)) << harness.session->report().last_refusal;
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty() && harness.frames().back() == 2; }));
    EXPECT_FALSE(harness.session->report().worker_fault);
    EXPECT_EQ(harness.decoder->output_payloads().back(), sliced);
}

// A real second picture in the unit is refused whichever order its slices
// are in, and so is the tail of a picture.
TEST(ZeroCopyInputMode, TwoPicturesOrATailAreRefusedWhateverTheSliceOrder) {
    struct Case {
        const char* name;
        std::vector<std::uint8_t> unit;
        const char* cause;
    };
    for (const Case& each : {Case{"two pictures", annex_b_of({p_slice(0, 1), p_slice(0, 2)}), "access_unit:several_pictures"},
                             Case{"two pictures, the second out of order",
                                  annex_b_of({p_slice(0, 1), p_slice(40, 2), p_slice(0, 2)}),
                                  "access_unit:several_pictures"},
                             Case{"a tail", annex_b_of({p_slice(40), p_slice(41)}), "access_unit:split_picture"}}) {
        SCOPED_TRACE(each.name);
        Harness harness{test::MockKnobs{.accepts_input_mode = true}};
        harness.release_delivered = true;
        harness.open();
        ASSERT_TRUE(harness.submit(idr_au()));
        const auto refused = harness.submit(each.unit);
        ASSERT_FALSE(refused.has_value());
        EXPECT_EQ(refused.error().code(), ErrorCode::codec_unsupported);
        EXPECT_TRUE(contains(harness.session->report().last_refusal, each.cause)) << harness.session->report().last_refusal;
    }
}

// A parameter set behind the picture begins the next access unit. Kept, it
// would let the unit's final sets hide the SPS the picture used: here a
// four-reference SPS of the same ID is redefined as the safe one after the IDR,
// and the unit must not reach the handle opened with the DPB off.
TEST(ZeroCopyInputMode, AParameterSetAfterThePictureIsRefused) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    // The same sequence twice, apart from the number of references.
    const test::H264Sps base{.profile_idc = 66, .poc_type = 2, .max_num_ref_frames = 1, .vui = false};
    test::H264Sps several = base;
    several.max_num_ref_frames = 4;
    const auto safe = test::h264_sps(base);
    const auto unsafe = test::h264_sps(several);
    const auto idr = test::h264_slice({.idr = true, .frame_num = 0, .poc_lsb = 0});
    const auto opened = annex_b_of({safe, test::h264_pps(), idr});
    ASSERT_EQ(inspect_access_unit(VideoCodec::h264, opened).dpb, DpbVerdict::skippable);
    ASSERT_TRUE(harness.submit(opened)) << harness.session->report().last_refusal;
    const auto queued = harness.decoder->output_payloads().size();
    const auto refused = harness.submit(annex_b_of({unsafe, test::h264_pps(), idr, safe}));
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code(), ErrorCode::codec_unsupported);
    EXPECT_TRUE(contains(harness.session->report().last_refusal, "access_unit:several_pictures"))
        << harness.session->report().last_refusal;
    EXPECT_EQ(harness.decoder->output_payloads().size(), queued);
}

// The mode of the decoder lasts for the handle, so also for the built-in
// picture that qualifies it: that picture's SPS must pass the same gate. The
// built-in H.265 pictures state a buffer of three, so a single-reference H.265
// stream still opens with the buffer kept; the H.264 ones pass.
TEST(ZeroCopyInputMode, ABuiltInPictureThatFailsTheGateKeepsTheBufferForTheHandle) {
    const KnownIdr* known = find_known_idr(VideoCodec::h265, 8, 1280, 720);
    ASSERT_NE(known, nullptr);
    ASSERT_NE(inspect_access_unit(VideoCodec::h265, known->access_unit).dpb, DpbVerdict::skippable);
    const auto info = inspect_access_unit(VideoCodec::h265, known->access_unit);
    std::vector<std::vector<std::uint8_t>> nals;
    for (const auto& set : info.parameter_sets) {
        const unsigned type = (set.front() >> 1U) & 0x3fU;
        nals.push_back(type == 33 ? test::h265_sps({.max_dec_pic_buffering_minus1 = {1}, .max_num_reorder = {0}})
                                  : type == 34 ? test::h265_pps() : set);
    }
    auto au = annex_b_of(nals);
    for (std::size_t at = 0; at + 4 < known->access_unit.size(); ++at) {
        const auto* bytes = known->access_unit.data() + at;
        if (bytes[0] == 0 && bytes[1] == 0 && bytes[2] == 1 && ((bytes[3] >> 1U) & 0x3fU) <= 31) {
            au.insert(au.end(), known->access_unit.begin() + static_cast<std::ptrdiff_t>(at), known->access_unit.end());
            break;
        }
    }
    const auto stream = inspect_access_unit(VideoCodec::h265, au);
    ASSERT_TRUE(stream.self_configuring(VideoCodec::h265));
    ASSERT_EQ(stream.dpb, DpbVerdict::skippable); // the stream alone would ask for no buffer
    Harness harness{test::MockKnobs{.codec = VideoCodec::h265, .accepts_input_mode = true}};
    harness.codec = VideoCodec::h265;
    harness.open();
    ASSERT_TRUE(harness.submit(au));
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty(); })) << harness.session->report().last_refusal;
    const std::vector<std::pair<std::uint32_t, std::int32_t>> controls{{test::kMockCompleteFrameControl, 0}};
    EXPECT_EQ(harness.decoder->controls_set(), controls);
    const auto open = event_line(harness, "gpu_open");
    EXPECT_TRUE(contains(open, "\"disable_dpb\":\"not_requested\"")) << open;
    EXPECT_TRUE(contains(open, "\"dpb_gate\":\"skippable\"")) << open;
    EXPECT_FALSE(harness.session->report().worker_fault);
}

// Complete-frame mode needs one whole access unit per OUTPUT buffer (§8):
// every submitted unit, parameter sets alone and a delimiter alone included,
// reaches the decoder as exactly one buffer of exactly its bytes, in order.
TEST(ZeroCopyInputMode, EverySubmittedUnitIsExactlyOneOutputBuffer) {
    Harness harness{test::MockKnobs{.accepts_input_mode = true}};
    harness.release_delivered = true;
    harness.open();
    const auto idr = idr_au();
    const auto sets = annex_b_of(inspect_access_unit(VideoCodec::h264, idr).parameter_sets);
    const std::vector<std::uint8_t> delimiter{0, 0, 0, 1, 0x09, 0xf0};
    const std::vector<std::vector<std::uint8_t>> units{idr, sets, delimiter, p_au(), sets, p_au()};
    for (const auto& unit : units) {
        ASSERT_TRUE(harness.submit(unit));
    }
    ASSERT_TRUE(harness.pump_until([&] { return !harness.frames().empty() && harness.frames().back() == 6; }))
        << harness.session->report().last_refusal;
    const auto payloads = harness.decoder->output_payloads();
    ASSERT_EQ(payloads.size(), units.size() + 1); // the known IDR first
    const KnownIdr* known = find_known_idr(VideoCodec::h264, 8, 1280, 720);
    EXPECT_TRUE(std::equal(payloads.front().begin(), payloads.front().end(), known->access_unit.begin(),
                           known->access_unit.end()));
    EXPECT_EQ(std::vector<std::vector<std::uint8_t>>(payloads.begin() + 1, payloads.end()), units);
    EXPECT_EQ(harness.session->report().opens, 1U);
}

TEST(ZeroCopySession, AReportedLastFlagIsThePreferredDrainBasis) {
    Harness harness{test::MockKnobs{VideoCodec::h264, 5, true}};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained() && harness.delivered() == 1; }));
    EXPECT_EQ(harness.session->report().open_drain_basis, DrainBasis::last_flag);
    EXPECT_EQ(harness.session->report().end_drain_basis, DrainBasis::last_flag);
}

TEST(ZeroCopySession, ProductionNeverAcceptsAProvisionalEntryEvenWhenOpened) {
    // The harness admission is the only way a provisional pool arms.
    Harness harness;
    auto runtime = harness.runtime(EntryStatus::provisional);
    runtime.admission = OpenAdmission::qualification_harness;
    auto opened = ZeroCopySession::open(runtime, harness.config());
    ASSERT_TRUE(opened.has_value());
    harness.session = std::move(opened.value());
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; }));
    EXPECT_TRUE(harness.saw_event("\"admission\":\"qualification_harness\""));
}

TEST(ZeroCopySession, RetiredAndReturnedLeasesAreRequeued) {
    Harness harness;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    // 60 pictures through a 9-buffer pool need every buffer back.
    std::size_t seen = 0;
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(harness.submit(p_au()));
        ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() > seen; }));
        seen = 0;
        std::vector<ZeroCopyPicture> taken;
        {
            const std::lock_guard lock{harness.mutex};
            taken.swap(harness.pictures);
        }
        for (auto& picture : taken) {
            auto lease = picture.slot->take();
            ASSERT_TRUE(lease);
            EXPECT_FALSE(picture.slot->take()); // taken once
            lease->mark_submitted(1);
            const int fd = test::make_fd();
            harness.fences->set(fd, FenceStatus::signalled);
            std::move(*lease).retire(*SyncFd::adopt(fd));
        }
    }
    const auto report = harness.session->report();
    EXPECT_EQ(report.dropped_credits, 0U);
    EXPECT_EQ(report.pool.buffers_quarantined, 0U);
    EXPECT_GE(report.pool.requeues, 50U);
}

TEST(ZeroCopySession, AHoldingPresenterCostsOnlyItsCreditsAndDecodeContinues) {
    Harness harness;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    // The presenter takes leases and never releases them.
    std::vector<FrameLease> held;
    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(harness.submit(p_au()));
        ASSERT_TRUE(harness.pump_until([&] {
            return harness.session->report().pictures_published + harness.session->report().dropped_credits
                >= static_cast<std::uint64_t>(i + 1);
        }));
        static_cast<void>(harness.session->pump(core::Milliseconds{0}));
        const std::lock_guard lock{harness.mutex};
        for (auto& picture : harness.pictures) {
            if (auto lease = picture.slot->take()) {
                held.push_back(std::move(*lease));
            }
        }
        harness.pictures.clear();
    }
    const auto report = harness.session->report();
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_EQ(held.size(), kPresenterCredits);
    EXPECT_GE(report.dropped_credits, 30U);
    EXPECT_EQ(report.pool.leases_outstanding_max, kPresenterCredits);
    held.clear();
}

TEST(ZeroCopySession, AKnownFrameMismatchIsATypedTerminalRefusalAndNothingPublishes) {
    struct Case {
        bool pass, imported, retired, touched;
        const char* refusal;
        bool quarantined; // GPU use unproven: the handle and its exports are kept
    };
    constexpr const char* mismatch = "layout_unqualified (cause known_frame_mismatch)";
    constexpr const char* unretired = "layout_unqualified (cause known_frame_unretired)";
    for (const Case& each : {Case{false, true, true, true, mismatch, false},
                             Case{true, false, false, false, mismatch, false}, // never reached the GPU
                             Case{true, true, false, true, unretired, true},
                             Case{false, true, false, true, mismatch, true},
                             Case{true, false, false, true, mismatch, true}}) {
        SCOPED_TRACE(testing::Message() << each.pass << each.imported << each.retired << each.touched);
        Harness harness;
        harness.checker->pass = each.pass;
        harness.checker->imported = each.imported;
        harness.checker->retired = each.retired;
        harness.checker->touched = each.touched;
        harness.open();
        ASSERT_TRUE(harness.submit(idr_au()));
        ASSERT_TRUE(harness.pump_until([&] { return !harness.errors.empty(); }));
        EXPECT_EQ(harness.errors.front(), ErrorCode::channel_unsupported_capability);
        const auto report = harness.session->report();
        EXPECT_EQ(report.worker_fault, ErrorCode::channel_unsupported_capability);
        EXPECT_EQ(report.last_refusal, each.refusal);
        EXPECT_EQ(report.pictures_published, 0U);
        EXPECT_EQ(harness.delivered(), 0U);
        harness.session->close();
        EXPECT_EQ(harness.decoder->closes(), each.quarantined ? 0U : harness.decoder->opens());
        EXPECT_EQ(harness.saw_event("gpu_pool_unresolved"), each.quarantined);
        if (each.quarantined) {
            for (const auto& plane : {harness.checker->frame().planes[0], harness.checker->frame().planes[1]}) {
                EXPECT_NE(fcntl(plane.fd, F_GETFD), -1);
            }
        }
        EXPECT_FALSE(harness.state->restart_required());
    }
}

// §8: only one SOURCE_CHANGE is the known IDR's; one queued right behind it
// must not be swallowed.
TEST(ZeroCopySession, ASecondSourceChangeBehindTheKnownIdrsRefusesTheOpen) {
    test::MockKnobs knobs;
    knobs.second_source_change = true;
    Harness harness{knobs};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    EXPECT_EQ(harness.session->report().last_refusal, "layout_unqualified (cause source_change_after_known_idr)");
    EXPECT_EQ(harness.session->report().opens, 0U);
    EXPECT_EQ(harness.delivered(), 0U);
}

// An IDR whose slices use PPS 0 while it carries only PPS 1 would decode with
// the PPS 0 the known IDR left in the decoder.
TEST(ZeroCopySession, AnIdrThatDoesNotCarryTheSetsItsSlicesReferenceIsNotAnEntryPoint) {
    const auto original = idr_au();
    const auto info = inspect_access_unit(VideoCodec::h264, original);
    const auto& pps = info.parameter_sets.back();
    auto changed = original;
    const auto at = std::search(changed.begin(), changed.end(), pps.begin(), pps.end());
    ASSERT_NE(at, changed.end());
    // pic_parameter_set_id ue(1) "010", seq_parameter_set_id ue(0) "1", stop bit.
    const std::vector<std::uint8_t> other{pps.front(), 0x58};
    const auto tail = changed.erase(at, at + static_cast<std::ptrdiff_t>(pps.size()));
    changed.insert(tail, other.begin(), other.end());
    Harness harness;
    harness.open();
    const auto refused = harness.submit(changed);
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(harness.session->report().last_refusal,
              "layout_unqualified (cause not_entry_point:unresolved_parameter_sets)");
    EXPECT_EQ(harness.decoder->opens(), 0U);
    ASSERT_TRUE(harness.submit(original));
}

// A requeue inside acquire() that returns only after the watchdog gave up must
// not let the new lease out, nor anything more reach the device.
TEST(ZeroCopySession, ALeaseStagedByATimedOutCallIsNeverPublished) {
    Harness harness;
    auto config = harness.config();
    config.timing.call_limit = 200ms;
    config.timing.teardown = 300ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(Harness::wait_until([&] { return harness.session->report().pictures_published == 1; }));
    harness.decoder->block(VIDIOC_QBUF, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
    ASSERT_TRUE(harness.submit(p_au())); // supersedes picture 1: acquire() requeues it
    ASSERT_TRUE(harness.decoder->wait_blocked());
    ASSERT_TRUE(Harness::wait_until([&] { return harness.session->report().worker_fault.has_value(); }));
    const unsigned reached = harness.decoder->ioctls();
    harness.decoder->release();
    harness.session->close();
    EXPECT_EQ(harness.session->report().pictures_published, 1U);
    EXPECT_EQ(harness.decoder->ioctls(), reached + 1); // only the call that was stuck
    EXPECT_EQ(harness.delivered(), 0U);
}

TEST(ZeroCopySession, AStallWithdrawsThePictureNobodyTookYet) {
    Harness harness;
    auto config = harness.config();
    config.timing.call_limit = 200ms;
    config.timing.teardown = 300ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(Harness::wait_until([&] { return harness.session->report().pictures_published == 1; }));
    harness.decoder->block(VIDIOC_DQEVENT);
    ASSERT_TRUE(harness.decoder->wait_blocked());
    ASSERT_TRUE(Harness::wait_until([&] { return harness.saw_event("decoder_call_blocked"); }));
    const auto pumped = harness.session->pump(core::Milliseconds{0});
    ASSERT_FALSE(pumped.has_value());
    EXPECT_EQ(pumped.error().code(), ErrorCode::restart_required);
    EXPECT_EQ(harness.delivered(), 0U);
    harness.decoder->release();
}

// §9: the last picture still in the mailbox goes back before the teardown
// clock starts, so a caller that stops pumping costs no restart.
TEST(ZeroCopySession, AnUntakenFinalPictureDoesNotRunOutTheTeardown) {
    Harness harness;
    auto config = harness.config();
    config.timing.teardown = 200ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(Harness::wait_until([&] { return harness.saw_event("gpu_pool_reclaimed")
                                              || harness.state->restart_required(); }));
    EXPECT_FALSE(harness.state->restart_required());
    EXPECT_TRUE(harness.saw_event("gpu_pool_reclaimed"));
    const auto report = harness.session->report();
    EXPECT_EQ(report.pictures_published, 1U);
    EXPECT_EQ(report.superseded, 1U);
}

// §11: the completion of the pass that drew a picture reaches the session's
// observer with that picture's identity.
TEST(ZeroCopySession, AWatchedFenceIsReportedAsSeenForItsPicture) {
    Harness harness;
    std::mutex mutex;
    std::vector<FrameIdentity> seen;
    auto config = harness.config();
    config.on_fence_seen = [&](const FrameIdentity& identity, std::uint64_t) {
        const std::lock_guard lock{mutex};
        seen.push_back(identity);
    };
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; }));
    std::optional<FrameLease> lease = harness.take_first();
    ASSERT_TRUE(lease);
    lease->mark_submitted(1);
    const int fd = test::make_fd();
    harness.fences->signal_same_file(fd);
    auto fence = SyncFd::adopt(fd);
    lease->watch_fence(*fence);
    ASSERT_TRUE(Harness::wait_until([&] {
        const std::lock_guard lock{mutex};
        return !seen.empty();
    }));
    {
        const std::lock_guard lock{mutex};
        EXPECT_EQ(seen.front().frame, 1U);
        EXPECT_EQ(seen.front().capture_generation, lease->frame().identity.capture_generation);
    }
    std::move(*lease).retire(std::move(*fence));
}

// The stall's terminal state and the withdrawal of the untaken picture are one
// step: a pump() at the first moment it can see the one cannot take the other.
TEST(ZeroCopySession, PumpDuringTheStallTransitionTakesNoPicture) {
    Harness harness;
    std::atomic<int> pumped{0}; // 1: refused restart_required, 2: anything else
    auto config = harness.config();
    config.timing.call_limit = 200ms;
    config.timing.teardown = 300ms;
    config.on_restart_required = [&] {
        const auto result = harness.session->pump(core::Milliseconds{0});
        pumped = !result.has_value() && result.error().code() == ErrorCode::restart_required ? 1 : 2;
    };
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(Harness::wait_until([&] { return harness.session->report().pictures_published == 1; }));
    harness.decoder->block(VIDIOC_DQEVENT);
    ASSERT_TRUE(harness.decoder->wait_blocked());
    ASSERT_TRUE(Harness::wait_until([&] { return pumped != 0; }));
    EXPECT_EQ(pumped, 1);
    EXPECT_EQ(harness.delivered(), 0U);
    harness.decoder->release();
}

// §9: capacity is reserved before a pool is allocated or imported.
TEST(ZeroCopySession, AnExhaustedPoolBudgetAllocatesAndImportsNothing) {
    for (const bool by_bytes : {false, true}) {
        SCOPED_TRACE(by_bytes);
        Harness harness;
        if (by_bytes) {
            ASSERT_FALSE(harness.state->admit_pool(1000001, 256ULL * 1024 * 1024 - 4096));
        } else {
            ASSERT_FALSE(harness.state->admit_pool(1000001, 1));
            ASSERT_FALSE(harness.state->admit_pool(1000002, 1));
        }
        harness.open();
        ASSERT_TRUE(harness.submit(idr_au()));
        ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
        EXPECT_EQ(harness.session->report().last_refusal,
                  std::string{"restart_required (cause "} + (by_bytes ? "live_byte_budget)" : "live_pool_budget)"));
        EXPECT_EQ(harness.decoder->capture_reqbufs(), 0U);
        EXPECT_EQ(harness.checker->checks(), 0U);
        harness.session->close();
        EXPECT_EQ(harness.decoder->closes(), harness.decoder->opens());
    }
}

TEST(ZeroCopySession, AReservationReturnsOnlyWithAProvenClose) {
    for (const bool unproven : {false, true}) {
        SCOPED_TRACE(unproven);
        Harness harness;
        harness.checker->pass = false;
        harness.checker->retired = !unproven;
        harness.open();
        ASSERT_TRUE(harness.submit(idr_au()));
        ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
        harness.session->close();
        ASSERT_FALSE(harness.state->admit_pool(1000001, 1));
        // A quarantined open keeps its place in the two-pool budget.
        EXPECT_EQ(harness.state->admit_pool(1000002, 1).has_value(), unproven);
    }
}

// A generation already retiring when a later call stalls is never reported
// reclaimed: its decoder cannot be closed any more.
TEST(ZeroCopySession, AfterAStallARetiringGenerationIsNotReclaimed) {
    Harness harness;
    auto config = harness.config();
    config.timing.call_limit = 200ms;
    config.timing.teardown = 2s;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; }));
    std::optional<FrameLease> lease = harness.take_first(); // keeps the first generation retiring
    ASSERT_TRUE(lease);
    ASSERT_TRUE(harness.submit(other_idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().opens == 2; }));
    harness.drop_pictures();
    harness.decoder->block(VIDIOC_QBUF, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    ASSERT_TRUE(Harness::wait_until([&] { return harness.session->report().worker_fault.has_value(); }));
    lease.reset();
    harness.decoder->release();
    harness.session->close();
    EXPECT_EQ(harness.state->join_retired(5s), 0U);
    EXPECT_FALSE(harness.saw_event("gpu_pool_reclaimed"));
}

// §9: the end of stream's second runs from end_of_stream(), wherever the owner
// is then, and a completion seen after it does not count.
TEST(ZeroCopySession, TheEndOfStreamDeadlineRunsFromTheRequest) {
    for (const bool draining : {false, true}) { // the owner late to notice, or late to see it complete
        SCOPED_TRACE(draining);
        Harness harness;
        auto config = harness.config();
        config.timing.call_limit = 3s;
        config.timing.drain_idle = 200ms;
        config.timing.drain_deadline = 400ms;
        harness.open(std::move(config));
        ASSERT_TRUE(harness.submit(idr_au()));
        ASSERT_TRUE(harness.submit(p_au()));
        ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; }));
        harness.drop_pictures();
        if (!draining) {
            harness.decoder->block(VIDIOC_DQEVENT);
            ASSERT_TRUE(harness.decoder->wait_blocked());
        }
        ASSERT_TRUE(harness.session->end_of_stream().has_value());
        if (draining) {
            ASSERT_TRUE(Harness::wait_until([&] { return harness.decoder->flushes() == 2; }));
            std::this_thread::sleep_for(30ms);
            harness.decoder->block(VIDIOC_DQEVENT);
            ASSERT_TRUE(harness.decoder->wait_blocked());
        }
        std::this_thread::sleep_for(600ms);
        harness.decoder->release();
        ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
        EXPECT_EQ(harness.session->report().end_drain_basis, DrainBasis::none);
        EXPECT_TRUE(harness.saw_event("\"result\":\"drain_incomplete\""));
        EXPECT_FALSE(harness.state->restart_required());
    }
}

// §8: switching an ID back to content an earlier definition in the same held AU
// had is a change.
TEST(ZeroCopySession, SwitchingAParameterSetBackToAReplacedDefinitionReopens) {
    const auto original = idr_au();
    const auto info = inspect_access_unit(VideoCodec::h264, original);
    ASSERT_EQ(info.parameter_sets.size(), 2U);
    const auto& pps = info.parameter_sets.back(); // B
    auto other = pps;                             // A
    other.back() ^= 0x01;
    const auto at = std::search(original.begin(), original.end(), pps.begin(), pps.end());
    ASSERT_NE(at, original.end());
    const auto offset = at - original.begin();
    auto twice = original; // ... A, B, slices
    std::vector<std::uint8_t> insert = other;
    insert.insert(insert.end(), {0, 0, 0, 1});
    twice.insert(twice.begin() + offset, insert.begin(), insert.end());
    auto back = original; // ... A, slices
    std::copy(other.begin(), other.end(), back.begin() + offset);
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(twice));
    ASSERT_TRUE(harness.submit(twice)); // the same again: no change
    ASSERT_TRUE(harness.submit(back));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    EXPECT_EQ(harness.session->report().opens, 2U) << harness.session->report().last_refusal;
    EXPECT_EQ(harness.session->report().pictures_published, 3U);
}

// The wait for an OUTPUT buffer to carry the flush is part of the drain.
TEST(ZeroCopySession, AFlushThatFindsNoOutputBufferEndsAtTheDrainDeadline) {
    for (const int waiting : {0, 3}) { // nothing, or more AUs, still unsent at the end
        SCOPED_TRACE(waiting);
        test::MockKnobs knobs;
        knobs.keep_stream_outputs = true;
        Harness harness{knobs};
        auto config = harness.config();
        config.timing.drain_deadline = 200ms;
        harness.open(std::move(config));
        ASSERT_TRUE(harness.submit(idr_au()));
        const std::vector<std::uint8_t> no_picture{0, 0, 0, 1, 0x06, 0x05, 0x01, 0x00, 0x80};
        for (int i = 0; i < 5 + waiting; ++i) { // with the IDR, all six buffers
            ASSERT_TRUE(harness.submit(no_picture));
        }
        const auto asked = std::chrono::steady_clock::now();
        ASSERT_TRUE(harness.session->end_of_stream().has_value());
        ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }, 3s));
        EXPECT_LT(std::chrono::steady_clock::now() - asked, 2s);
        const auto report = harness.session->report();
        EXPECT_EQ(report.end_drain_basis, DrainBasis::none);
        EXPECT_EQ(report.lost_eos, 1U + static_cast<unsigned>(waiting));
        EXPECT_TRUE(harness.saw_event("\"result\":\"drain_incomplete\""));
    }
}

TEST(ZeroCopySession, ATransientlyRefusedFlushIsRetriedWithinTheDrain) {
    test::MockKnobs knobs;
    knobs.stream_flush_again = 3;
    Harness harness{knobs};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    const auto report = harness.session->report();
    EXPECT_EQ(report.faults, 0U) << report.last_refusal;
    EXPECT_EQ(report.lost_eos, 0U);
    EXPECT_NE(report.end_drain_basis, DrainBasis::none);
    EXPECT_EQ(report.pictures_published, 2U);
}

TEST(ZeroCopySession, AReplacedPoolAfterTheHeldAuRefusesWithoutRetrying) {
    Harness harness{test::MockKnobs{VideoCodec::h264, 5, false, true}};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    EXPECT_EQ(harness.session->report().last_refusal, "layout_unqualified (cause pool_replaced)");
    EXPECT_EQ(harness.decoder->opens(), 1U);
    EXPECT_EQ(harness.delivered(), 0U);
}

TEST(ZeroCopySession, AReplacedAllocationOnRestartRefuses) {
    Harness harness{test::MockKnobs{VideoCodec::h264, 5, false, false, true}};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    EXPECT_EQ(harness.session->report().last_refusal, "layout_unqualified (cause pool_identity_changed)");
}

TEST(ZeroCopySession, AMissedStreamChangeFaultsAndReopensAtTheNextEligibleAu) {
    test::MockKnobs knobs;
    knobs.source_change_before_picture = 3;
    Harness harness{knobs};
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; })); // the new pool published
    harness.drop_pictures();
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(harness.submit(p_au()));
    }
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().faults == 1; }));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().awaiting_idr; }));
    const auto rejected = harness.submit(p_au());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_GE(harness.session->report().lost_stream_change, 1U);
    EXPECT_FALSE(harness.session->report().worker_fault);
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().opens == 2; }));
}

TEST(ZeroCopySession, AChangedConfigurationDrainsTheOldHandleBeforeAFreshOpen) {
    Harness harness;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.submit(other_idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    const auto report = harness.session->report();
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_EQ(report.opens, 2U);
    EXPECT_EQ(report.pictures_published, 5U);
    EXPECT_EQ(report.lost_stream_change, 0U);
    EXPECT_TRUE(harness.saw_event("\"reason\":\"stream_change\""));
}

// §8: only the PPS differs (the SPS and so every parsed field are the same).
TEST(ZeroCopySession, AChangedPictureParameterSetAloneAlsoReopens) {
    auto changed = idr_au();
    const auto info = inspect_access_unit(VideoCodec::h264, changed);
    const auto& pps = info.parameter_sets.back();
    const auto at = std::search(changed.begin(), changed.end(), pps.begin(), pps.end());
    ASSERT_NE(at, changed.end());
    at[static_cast<std::ptrdiff_t>(pps.size()) - 1] ^= 0x01;
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(idr_au())); // repeated sets: no change
    ASSERT_TRUE(harness.submit(changed));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    EXPECT_EQ(harness.session->report().opens, 2U) << harness.session->report().last_refusal;
    EXPECT_EQ(harness.session->report().pictures_published, 3U);
}

// #316: the known IDR with `extra` parameter sets (NALs, header included)
// behind its own, ahead of its slices. Its slices still name only its own PPS.
std::vector<std::uint8_t> idr_with_extra_sets(const std::vector<std::vector<std::uint8_t>>& extra,
                                              bool change_own_pps = false) {
    const auto au = idr_au();
    auto sets = inspect_access_unit(VideoCodec::h264, au).parameter_sets;
    if (change_own_pps) {
        sets.back().back() ^= 0x01; // another definition of the same PPS ID
    }
    sets.insert(sets.end(), extra.begin(), extra.end());
    for (std::size_t at = 0; at + 3 < au.size(); ++at) {
        if (au[at] == 0 && au[at + 1] == 0 && au[at + 2] == 1 && (au[at + 3] & 0x1fU) == 5) {
            auto result = annex_b_of(sets);
            result.insert(result.end(), {0, 0, 1});
            result.insert(result.end(), au.begin() + static_cast<std::ptrdiff_t>(at + 3), au.end());
            return result;
        }
    }
    return {};
}

// A P slice at macroblock 0 of the known IDR's stream that names PPS `pps_id`.
std::vector<std::uint8_t> p_au_on_pps(std::uint32_t pps_id) {
    SliceContext context;
    static_cast<void>(inspect_access_unit(VideoCodec::h264, idr_au(), &context));
    const auto& sps = context.sps.begin()->second;
    return annex_b_of({test::h264_slice({.frame_num = 1,
                                         .poc_lsb = 2,
                                         .pps_id = pps_id,
                                         .frame_num_bits = sps.frame_num_bits,
                                         .poc_lsb_bits = sps.poc_type == 0 ? sps.poc_lsb_bits : 0U})});
}

// Whether the decoder was last given `data`.
bool last_queued(Harness& harness, const std::vector<std::uint8_t>& data) {
    const auto payloads = harness.decoder->output_payloads();
    return !payloads.empty() && payloads.back() == data;
}

// #316: a unit whose slice names a PPS the decoder handle does not know (or
// one whose SPS it lacks) never reaches the decoder. The stream recovers at the
// next self-configuring IDR, as after a lost unit, without a fault.
void expect_dropped_then_recovered(Harness& harness, const std::vector<std::uint8_t>& bad, std::uint64_t opens) {
    const auto before = harness.decoder->output_payloads();
    const auto earlier = std::count(before.begin(), before.end(), bad); // decoded by an earlier handle
    ASSERT_TRUE(harness.submit(bad)) << harness.session->report().last_refusal;
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().awaiting_idr; }));
    EXPECT_EQ(harness.session->report().lost_unknown_parameter_set, 1U);
    EXPECT_TRUE(harness.saw_event("\"cause\":\"unknown_parameter_set\""));
    const auto payloads = harness.decoder->output_payloads();
    EXPECT_EQ(payloads.size(), before.size());
    const auto rejected = harness.submit(p_au());
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code(), ErrorCode::ipc_consumer_rejected);
    // Recovery: the next IDR, then decoding goes on.
    ASSERT_TRUE(harness.submit(idr_au())) << harness.session->report().last_refusal;
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    const auto report = harness.session->report();
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_FALSE(report.awaiting_idr);
    EXPECT_EQ(report.opens, opens);
    const auto after = harness.decoder->output_payloads();
    EXPECT_EQ(std::count(after.begin(), after.end(), bad), earlier);
    ASSERT_GE(after.size(), 2U);
    EXPECT_EQ(after[after.size() - 2], idr_au());
    EXPECT_EQ(after.back(), p_au());
}


TEST(ZeroCopySession, ASliceNamingAnUnknownPpsIsDroppedAndTheStreamRecoversAtTheNextIdr) {
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return last_queued(harness, p_au()); }));
    expect_dropped_then_recovered(harness, p_au_on_pps(1), 2); // recovery opens a fresh handle
}

// PPS 1 is defined with the handle's configuration, but on SPS 1, which never was.
TEST(ZeroCopySession, ASliceWhosePpsNamesAnUnknownSpsIsDropped) {
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_with_extra_sets({test::h264_pps(false, 1, false, 1)})));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return last_queued(harness, p_au()); }));
    expect_dropped_then_recovered(harness, p_au_on_pps(1), 2); // recovery opens a fresh handle
}

// PPS 1 was known to the first handle only: the second opened for a changed
// PPS 0 and was never given PPS 1, though the stream defined it earlier.
TEST(ZeroCopySession, AfterAReopenAPpsKnownOnlyToTheRetiredHandleIsDropped) {
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_with_extra_sets({test::h264_pps(false, 1)})));
    ASSERT_TRUE(harness.submit(p_au_on_pps(1))); // fine on the first handle
    const auto changed = idr_with_extra_sets({}, true);
    ASSERT_TRUE(harness.submit(changed));
    ASSERT_TRUE(harness.pump_until([&] {
        return harness.session->report().opens == 2 && last_queued(harness, changed);
    }));
    EXPECT_EQ(harness.session->report().lost_unknown_parameter_set, 0U);
    // The recovery IDR changes PPS 0 back: a third handle.
    expect_dropped_then_recovered(harness, p_au_on_pps(1), 3);
}

// A stream that keeps naming sets it never gave the decoder is refused on the
// third episode within timing.unknown_set_window (10 s by default).
TEST(ZeroCopySession, AStreamThatKeepsNamingUnknownSetsIsRefused) {
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    for (int episode = 1; episode <= 3; ++episode) {
        SCOPED_TRACE(episode);
        ASSERT_TRUE(harness.submit(idr_au())) << harness.session->report().last_refusal;
        ASSERT_TRUE(harness.submit(p_au_on_pps(1)));
        ASSERT_TRUE(harness.pump_until([&] {
            return harness.session->report().lost_unknown_parameter_set == static_cast<std::uint64_t>(episode);
        }));
    }
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    EXPECT_EQ(*harness.session->report().worker_fault, ErrorCode::codec_unsupported);
    EXPECT_NE(harness.session->report().last_refusal.find("unknown_parameter_set"), std::string::npos);
}

// #316 review: a recovery IDR submitted behind the bad unit before the owner
// reached it (OUTPUT backpressure) already recovers the stream on the same
// handle: the drop must not leave the intake waiting for another IDR. That IDR
// opens the fresh handle.
TEST(ZeroCopySession, ARecoveryIdrQueuedBehindTheDroppedUnitKeepsTheIntakeOpen) {
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    // The built-in known IDR has the same bytes: wait for the stream's too.
    ASSERT_TRUE(harness.pump_until([&] {
        const auto payloads = harness.decoder->output_payloads();
        return std::count(payloads.begin(), payloads.end(), idr_au()) == 2;
    }));
    const auto before = harness.decoder->output_payloads().size();
    harness.decoder->block(VIDIOC_QBUF, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.decoder->wait_blocked()); // the owner is inside that unit's QBUF
    ASSERT_TRUE(harness.submit(p_au_on_pps(1)));
    ASSERT_TRUE(harness.submit(idr_au())); // the recovery, queued already
    ASSERT_TRUE(harness.submit(p_au()));
    harness.decoder->release();
    ASSERT_TRUE(harness.pump_until([&] {
        return harness.session->report().opens == 2 && last_queued(harness, p_au());
    }));
    auto report = harness.session->report();
    EXPECT_EQ(report.lost_unknown_parameter_set, 1U);
    EXPECT_FALSE(report.awaiting_idr);
    const auto queued = harness.decoder->output_payloads().size();
    EXPECT_GT(queued, before + 2);
    ASSERT_TRUE(harness.submit(p_au())) << "the intake still waits for an IDR";
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained(); }));
    report = harness.session->report();
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_EQ(harness.decoder->output_payloads().size(), queued + 1);
}

// #316 review: a unit that brings its own PPS 1, on an SPS 1 nobody defined,
// cannot open a handle either. It goes through the same rule instead of being
// lost to a change, and repeating it ends the stream.
TEST(ZeroCopySession, ARepeatedInlinePpsOnAnUnknownSpsIsOneRuleNotAReopen) {
    auto bad = annex_b_of({test::h264_pps(false, 1, false, 1)});
    const auto slice = p_au_on_pps(1);
    bad.insert(bad.end(), slice.begin(), slice.end());
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    for (int episode = 1; episode <= 3; ++episode) {
        SCOPED_TRACE(episode);
        ASSERT_TRUE(harness.submit(idr_au())) << harness.session->report().last_refusal;
        ASSERT_TRUE(harness.submit(bad)) << harness.session->report().last_refusal;
        ASSERT_TRUE(harness.pump_until([&] {
            return harness.session->report().lost_unknown_parameter_set == static_cast<std::uint64_t>(episode);
        }));
    }
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    const auto report = harness.session->report();
    EXPECT_EQ(*report.worker_fault, ErrorCode::codec_unsupported);
    EXPECT_EQ(report.opens, 3U); // each recovery IDR opened a fresh handle
    EXPECT_EQ(report.lost_stream_change, 0U);
}

// #316 review: PPS 1 was defined on SPS 0 for the first handle. A dropped unit
// redefines it onto an SPS 1 nobody sent; the recovery IDR carries a subset of
// the first handle's sets. A later slice naming PPS 1 must not decode with the
// first handle's stale definition: the recovery opened a fresh handle.
TEST(ZeroCopySession, AfterADroppedRedefinitionASubsetRecoveryForgetsTheOldDefinition) {
    auto redefined = annex_b_of({test::h264_pps(false, 1, false, 1)});
    const auto slice = p_au_on_pps(1);
    redefined.insert(redefined.end(), slice.begin(), slice.end());
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_with_extra_sets({test::h264_pps(false, 1)})));
    ASSERT_TRUE(harness.submit(redefined));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().lost_unknown_parameter_set == 1; }));
    ASSERT_TRUE(harness.submit(idr_au())); // SPS 0 and PPS 0 only
    const auto before = harness.decoder->output_payloads();
    ASSERT_TRUE(harness.submit(p_au_on_pps(1)));
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().lost_unknown_parameter_set == 2; }));
    const auto after = harness.decoder->output_payloads();
    EXPECT_EQ(std::count(after.begin(), after.end(), slice), std::count(before.begin(), before.end(), slice));
    EXPECT_FALSE(harness.session->report().worker_fault);
}

// #316 review: escalation counts episodes within timing.unknown_set_window
// only. Episodes further apart than that never end the stream.
TEST(ZeroCopySession, UnknownSetEpisodesFurtherApartThanTheWindowDoNotEscalate) {
    Harness harness;
    harness.release_delivered = true;
    auto config = harness.config();
    config.timing.unknown_set_window = 200ms;
    harness.open(std::move(config));
    for (int episode = 1; episode <= 4; ++episode) {
        SCOPED_TRACE(episode);
        ASSERT_TRUE(harness.submit(idr_au())) << harness.session->report().last_refusal;
        ASSERT_TRUE(harness.submit(p_au_on_pps(1)));
        ASSERT_TRUE(harness.pump_until([&] {
            return harness.session->report().lost_unknown_parameter_set == static_cast<std::uint64_t>(episode);
        }));
        std::this_thread::sleep_for(600ms);
    }
    const auto report = harness.session->report();
    EXPECT_FALSE(report.worker_fault) << report.last_refusal;
    EXPECT_TRUE(harness.saw_event("\"episodes_in_window\":1"));
    EXPECT_FALSE(harness.saw_event("\"episodes_in_window\":2"));
}

// #316 review: a window that holds no time would make every episode the only one.
TEST(ZeroCopySession, ANonPositiveUnknownSetWindowIsRefusedAtOpen) {
    for (const auto window : {0ms, -1ms}) {
        Harness harness;
        auto config = harness.config();
        config.timing.unknown_set_window = window;
        const auto opened = ZeroCopySession::open(harness.runtime(), std::move(config));
        ASSERT_FALSE(opened.has_value());
        EXPECT_EQ(opened.error().code(), ErrorCode::invalid_argument);
    }
}

// #316 review: a unit that brings PPS 1 with forbidden_zero_bit set (a set the
// decoder skips) and a slice naming it takes the unknown-set rule, not the
// change drain, and repeating it ends the stream.
TEST(ZeroCopySession, ARepeatedPpsWithAForeignHeaderTakesTheUnknownSetRule) {
    const auto sets = inspect_access_unit(VideoCodec::h264, idr_au()).parameter_sets;
    auto pps = test::h264_pps(false, 1);
    pps[0] |= 0x80U;
    auto bad = annex_b_of({sets.front(), pps}); // the stream's SPS 0, then the bad PPS 1
    const auto slice = p_au_on_pps(1);
    bad.insert(bad.end(), slice.begin(), slice.end());
    Harness harness;
    harness.release_delivered = true;
    harness.open();
    for (int episode = 1; episode <= 3; ++episode) {
        SCOPED_TRACE(episode);
        ASSERT_TRUE(harness.submit(idr_au())) << harness.session->report().last_refusal;
        ASSERT_TRUE(harness.submit(bad)) << harness.session->report().last_refusal;
        ASSERT_TRUE(harness.pump_until([&] {
            return harness.session->report().lost_unknown_parameter_set == static_cast<std::uint64_t>(episode);
        }));
    }
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    EXPECT_EQ(*harness.session->report().worker_fault, ErrorCode::codec_unsupported);
    const auto queued = harness.decoder->output_payloads();
    EXPECT_EQ(std::count(queued.begin(), queued.end(), bad), 0);
}

TEST(ZeroCopySession, AMissingPictureLeavesTheEndDrainIncompleteAndCounted) {
    test::MockKnobs knobs;
    knobs.drop_timestamp = 17; // the second stream AU
    Harness harness{knobs};
    auto config = harness.config();
    config.timing.drain_deadline = 200ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.session->end_of_stream().has_value());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->drained() && !harness.errors.empty(); }));
    EXPECT_EQ(harness.errors.front(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(harness.session->report().lost_eos, 1U);
    EXPECT_EQ(harness.session->report().end_drain_basis, DrainBasis::none);
}

TEST(ZeroCopySession, IntakeRefusalsConsumeNothing) {
    Harness harness;
    auto config = harness.config();
    config.intake_bytes = idr_au().size() + 4;
    harness.open(std::move(config));
    const auto early = harness.submit(p_au());
    ASSERT_FALSE(early.has_value());
    EXPECT_EQ(early.error().code(), ErrorCode::ipc_consumer_rejected);
    EXPECT_EQ(harness.session->report().discarded_awaiting_idr, 1U);
    auto big = idr_au();
    big.resize(big.size() + 5, 0);
    const auto full = harness.submit(big);
    ASSERT_FALSE(full.has_value());
    EXPECT_EQ(full.error().code(), ErrorCode::ipc_queue_full);
    ASSERT_TRUE(harness.submit(idr_au())); // the same timestamp is still free
}

TEST(ZeroCopySession, UnsupportedStreamsAreRefusedTyped) {
    Harness harness;
    harness.open();
    const auto cut = harness.submit({0, 0, 1, 0x67, 0x42});
    ASSERT_FALSE(cut.has_value());
    EXPECT_EQ(cut.error().code(), ErrorCode::codec_unsupported);
    EXPECT_EQ(harness.session->report().worker_fault, ErrorCode::codec_unsupported);
}

// #297 F2: a QBUF that never returns on the running handle.
TEST(ZeroCopySession, AHungQbufBecomesRestartRequiredAndCloseReturns) {
    Harness harness;
    auto config = harness.config();
    config.timing.call_limit = 200ms;
    config.timing.teardown = 300ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; }));
    harness.drop_pictures();
    harness.decoder->block(VIDIOC_QBUF, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    const auto blocked = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    EXPECT_LT(std::chrono::steady_clock::now() - blocked, 1s);
    EXPECT_EQ(harness.session->report().worker_fault, ErrorCode::restart_required);
    EXPECT_TRUE(harness.state->restart_required());
    const auto refused = harness.submit(p_au());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().code(), ErrorCode::restart_required);
    const auto closing = std::chrono::steady_clock::now();
    harness.session->close();
    EXPECT_LT(std::chrono::steady_clock::now() - closing, 1s);
    EXPECT_TRUE(harness.saw_event("decoder_call_blocked"));
    // A new open is refused until the process restarts.
    EXPECT_EQ(check_zero_copy(harness.runtime(), protocol::VideoProfile{1280, 720, 30}),
              (Refusal{GpuRefusal::restart_required, "restart_pending"}));
    harness.decoder->release();
}

// #297 F2 on the return path: the owner's poll requeues a picture the
// presenter gave back, and that CAPTURE QBUF never returns. The watchdog turns
// it into restart_required and close() does not wait for the stuck call.
TEST(ZeroCopySession, AHungCaptureRequeueBecomesRestartRequiredAndCloseReturns) {
    Harness harness;
    auto config = harness.config();
    config.timing.call_limit = 200ms;
    config.timing.teardown = 300ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; }));
    harness.decoder->block(VIDIOC_QBUF, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
    harness.drop_pictures(); // the lease goes back: the owner's next poll requeues it, unprompted
    ASSERT_TRUE(harness.decoder->wait_blocked());
    const auto blocked = std::chrono::steady_clock::now();
    // Every session call below runs under its own guard: one that blocks behind
    // the stuck QBUF fails the test (and releases the call) instead of hanging.
    const auto guarded = [&](std::chrono::milliseconds outer, auto call) {
        auto future = std::async(std::launch::async, std::move(call));
        if (future.wait_for(outer) == std::future_status::ready) {
            future.get();
            return true;
        }
        harness.decoder->release();
        future.get();
        return false;
    };
    bool faulted = false;
    std::chrono::steady_clock::duration fault_latency{};
    ASSERT_TRUE(guarded(10s, [&] {
        faulted = harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); });
        fault_latency = std::chrono::steady_clock::now() - blocked;
    })) << "pump blocked behind the stuck QBUF";
    ASSERT_TRUE(faulted);
    // The watchdog's bound: the 200 ms call limit plus margin for scheduling.
    EXPECT_LT(fault_latency, 1s) << "the stall was reported late";
    EXPECT_EQ(harness.session->report().worker_fault, ErrorCode::restart_required);
    EXPECT_TRUE(harness.state->restart_required());
    std::optional<ErrorCode> pumped;
    ASSERT_TRUE(guarded(5s, [&] {
        const auto result = harness.session->pump(core::Milliseconds{0});
        if (!result.has_value()) {
            pumped = result.error().code();
        }
    })) << "pump(0) blocked behind the stuck QBUF";
    EXPECT_EQ(pumped, ErrorCode::restart_required);
    std::chrono::steady_clock::duration closing{};
    ASSERT_TRUE(guarded(5s, [&] {
        const auto started = std::chrono::steady_clock::now();
        harness.session->close();
        closing = std::chrono::steady_clock::now() - started;
    })) << "close() waited for the stuck QBUF";
    EXPECT_LT(closing, 1s); // the teardown wait (300 ms) plus slack
    EXPECT_TRUE(harness.saw_event("decoder_call_blocked"));
    harness.decoder->release(); // ~Harness joins the adopted owner: no thread is leaked
}

TEST(ZeroCopySession, AHungCallDuringTheOpenIsBoundedByTheOpenDeadline) {
    Harness harness;
    auto config = harness.config();
    config.timing.open_deadline = 300ms;
    config.timing.teardown = 200ms;
    harness.open(std::move(config));
    harness.decoder->block(VIDIOC_REQBUFS);
    const auto started = std::chrono::steady_clock::now();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.decoder->wait_blocked());
    ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().worker_fault.has_value(); }));
    EXPECT_LT(std::chrono::steady_clock::now() - started, 2s);
    EXPECT_EQ(harness.session->report().worker_fault, ErrorCode::restart_required);
    // The call returns late and the owner unwinds the open: still one fault,
    // with the stall as its cause.
    harness.decoder->release();
    ASSERT_TRUE(Harness::wait_until([&] { return harness.saw_event("\"result\":\"refused\""); }));
    std::this_thread::sleep_for(20ms);
    const auto report = harness.session->report();
    EXPECT_EQ(report.faults, 1U);
    EXPECT_EQ(report.last_refusal, "restart_required (cause decoder_call_blocked:v4l2_ioctl)");
    harness.session->close();
}

// Mappings of a mock export's memory in this process.
std::size_t mappings_of(ino_t inode) {
    std::ifstream maps{"/proc/self/maps"};
    std::size_t count = 0;
    for (std::string line; std::getline(maps, line);) {
        count += line.find(" " + std::to_string(inode) + " ") != std::string::npos
                && line.find("mock-decoder") != std::string::npos
            ? 1U
            : 0U;
    }
    return count;
}

// §9: a STREAMOFF that stalls during cleanup and returns late proves nothing
// stopped: no export or mapping is released and the reservation stays.
TEST(ZeroCopySession, ACleanupThatStallsKeepsTheDecodersAllocations) {
    for (const bool partial_open : {false, true}) { // a refused open, or an open that never completed
        SCOPED_TRACE(partial_open);
        Harness harness;
        harness.checker->pass = false;
        auto config = harness.config();
        config.timing.open_deadline = 300ms;
        config.timing.teardown = 200ms;
        harness.open(std::move(config));
        harness.decoder->block(partial_open ? VIDIOC_SUBSCRIBE_EVENT : VIDIOC_STREAMOFF);
        ASSERT_TRUE(harness.submit(idr_au()));
        ASSERT_TRUE(harness.decoder->wait_blocked());
        ASSERT_TRUE(Harness::wait_until([&] { return harness.session->report().worker_fault.has_value(); }));
        // What the decoder holds while stuck (a plane's duplicate export it
        // closed during the open is not among them).
        std::vector<std::pair<int, ino_t>> exports;
        std::vector<std::size_t> mapped;
        for (const auto& [fd, inode] : harness.decoder->exported_fds()) {
            struct stat info {};
            if (fstat(fd, &info) == 0 && info.st_ino == inode) {
                exports.emplace_back(fd, inode);
                mapped.push_back(mappings_of(inode));
            }
        }
        ASSERT_GE(exports.size(), partial_open ? 6U : 15U); // 6 OUTPUT, and 9 CAPTURE
        harness.decoder->release();
        ASSERT_TRUE(Harness::wait_until([&] { return harness.saw_event("\"result\":\"refused\""); }));
        // Once the cleanup has unwound, and before close() would hide it: the
        // stall is the one fault, also when it came after the refusal.
        std::this_thread::sleep_for(100ms);
        const auto report = harness.session->report();
        EXPECT_EQ(report.faults, 1U);
        EXPECT_EQ(report.last_refusal, "restart_required (cause decoder_call_blocked:v4l2_ioctl)");
        harness.session->close();
        EXPECT_EQ(harness.state->join_retired(5s), 0U);
        for (std::size_t i = 0; i < exports.size(); ++i) {
            struct stat info {};
            ASSERT_EQ(fstat(exports[i].first, &info), 0) << i;
            EXPECT_EQ(info.st_ino, exports[i].second) << i;
            EXPECT_EQ(mappings_of(exports[i].second), mapped[i]) << i;
        }
        EXPECT_EQ(harness.state->live_pools(), partial_open ? 0U : 1U);
        EXPECT_EQ(harness.decoder->closes(), 0U);
    }
}

// §7: an IDR already queued when a fault comes is the recovery: what follows it
// is accepted, unless something was refused in between.
TEST(ZeroCopySession, AQueuedRecoveryIdrReopensTheIntake) {
    for (const bool refused_meanwhile : {false, true}) {
        SCOPED_TRACE(refused_meanwhile);
        test::MockKnobs knobs;
        knobs.keep_stream_outputs = true;
        Harness harness{knobs};
        harness.release_delivered = true;
        auto config = harness.config();
        config.timing.retention = 1500ms;
        config.timing.open_deadline = 4s;
        harness.open(std::move(config));
        ASSERT_TRUE(harness.submit(idr_au()));
        ASSERT_TRUE(Harness::wait_until([&] { return harness.session->report().opens == 1; }));
        const std::vector<std::uint8_t> no_picture{0, 0, 0, 1, 0x06, 0x05, 0x01, 0x00, 0x80};
        for (int i = 0; i < 5; ++i) { // with the first IDR, all six OUTPUT buffers
            ASSERT_TRUE(harness.submit(no_picture));
        }
        // Later, so that its own retention outlasts the first IDR's.
        std::this_thread::sleep_for(800ms);
        ASSERT_TRUE(harness.submit(idr_au())); // waits in the intake
        if (refused_meanwhile) {
            harness.decoder->block(VIDIOC_G_CROP); // holds the reopen
        }
        ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().faults == 1; }));
        if (refused_meanwhile) {
            ASSERT_TRUE(harness.decoder->wait_blocked());
            EXPECT_FALSE(harness.submit(p_au()).has_value());
            harness.decoder->release();
        }
        ASSERT_TRUE(harness.pump_until([&] { return harness.session->report().opens == 2; }));
        EXPECT_EQ(harness.session->report().awaiting_idr, refused_meanwhile);
        const auto next = harness.submit(p_au());
        EXPECT_EQ(next.has_value(), !refused_meanwhile);
        if (refused_meanwhile) {
            EXPECT_EQ(next.error().code(), ErrorCode::ipc_consumer_rejected);
        }
    }
}

TEST(ZeroCopySession, CloseWhileThePresenterStillHoldsALeaseReclaimsAfterItRetires) {
    Harness harness;
    harness.open();
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; }));
    std::optional<FrameLease> lease = harness.take_first();
    ASSERT_TRUE(lease);
    lease->mark_submitted(1);
    const auto closing = std::chrono::steady_clock::now();
    harness.session->close();
    EXPECT_LT(std::chrono::steady_clock::now() - closing, 500ms);
    {
        const std::lock_guard lock{harness.mutex};
        EXPECT_EQ(harness.detached, std::vector<std::uint64_t>{lease->frame().identity.capture_generation});
    }
    const int fd = test::make_fd();
    harness.fences->set(fd, FenceStatus::signalled);
    std::move(*lease).retire(*SyncFd::adopt(fd));
    lease.reset();
    EXPECT_EQ(harness.state->join_retired(5s), 0U);
    EXPECT_FALSE(harness.state->restart_required());
    EXPECT_EQ(harness.decoder->closes(), harness.decoder->opens());
}

TEST(ZeroCopySession, APresenterThatNeverRetiresMakesTeardownRestartRequired) {
    Harness harness;
    auto config = harness.config();
    config.timing.teardown = 200ms;
    harness.open(std::move(config));
    ASSERT_TRUE(harness.submit(idr_au()));
    ASSERT_TRUE(harness.submit(p_au()));
    ASSERT_TRUE(harness.pump_until([&] { return harness.delivered() == 1; }));
    std::optional<FrameLease> lease = harness.take_first();
    lease->mark_submitted(1);
    harness.session->close();
    EXPECT_EQ(harness.state->join_retired(5s), 0U);
    EXPECT_TRUE(harness.state->restart_required());
    EXPECT_EQ(harness.decoder->closes(), 0U); // unsafe resources are kept
    lease.reset();
}

} // namespace
} // namespace aa::consumer::gpu
