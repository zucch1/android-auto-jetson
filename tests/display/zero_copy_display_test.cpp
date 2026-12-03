// SPDX-License-Identifier: GPL-3.0-or-later
// The reference display's route A decode sessions against a mock decoder: the
// DecodeSession seam, frames carrying leased pictures, telemetry completions
// and the report the controller reads.
#include "ZeroCopyDisplay.hpp"

#include "../consumer/gpu/GpuFakes.hpp"
#include "../consumer/gpu/MockDecoder.hpp"

#include <aa/consumer/gpu/KnownFrame.hpp>
#include <aa/consumer/gpu/ZeroCopyPicture.hpp>

#include <gtest/gtest.h>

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

TEST(ZeroCopyDisplay, AnUnlistedLayoutIsRefusedAtOpen) {
    auto decoder = std::make_shared<test::MockDecoder>();
    auto value = runtime(decoder);
    value.allowlist = nullptr; // the shipped, empty one
    std::vector<std::string> events;
    SessionHooks hooks;
    hooks.on_event = [&](std::string line) { events.push_back(std::move(line)); };
    consumer::DecodeConfig config;
    config.caps = protocol::VideoProfile{1280, 720, 30};
    const auto opened = decode_sessions(value, hooks)(config);
    ASSERT_FALSE(opened.has_value());
    EXPECT_EQ(opened.error().code(), ErrorCode::channel_unsupported_capability);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_NE(events[0].find("layout_unqualified (cause unknown_configuration)"), std::string::npos);
}

} // namespace
} // namespace aa::display::zero_copy
