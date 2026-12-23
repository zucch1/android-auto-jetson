// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/FrameDescriptor.hpp>
#include <aa/consumer/gpu/VideoPath.hpp>

#include <gtest/gtest.h>

#include <limits>

namespace aa::consumer::gpu {
namespace {

GpuFrame nv12_frame() {
    GpuFrame frame;
    frame.coded_width = 1920;
    frame.coded_height = 1088;
    frame.visible = Rect{0, 0, 1920, 1080};
    frame.fourcc = kFourccNv12;
    frame.bit_depth = 8;
    frame.plane_count = 2;
    frame.planes[0] = PlaneDescriptor{7, 42, 0, 1920};
    frame.planes[1] = PlaneDescriptor{7, 42, 2211840, 1920};
    frame.modifier = 0;
    return frame;
}

const AllocationInfo kAllocation{42, 3317760};

std::optional<Refusal> check(const GpuFrame& frame) {
    return validate_descriptor(frame, std::span<const AllocationInfo>{&kAllocation, 1});
}

TEST(GpuDescriptor, AcceptsSharedFdNv12WithinBounds) { EXPECT_EQ(check(nv12_frame()), std::nullopt); }

TEST(GpuDescriptor, FourccNamesAreDrmCodes) {
    EXPECT_EQ(kFourccNv12, 0x3231564eU);
    EXPECT_EQ(kFourccP010, 0x30313050U);
}

TEST(GpuDescriptor, RefusesFormatAndDepthMismatch) {
    auto frame = nv12_frame();
    frame.bit_depth = 10;
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "bit_depth"}));
    frame = nv12_frame();
    frame.fourcc = fourcc_code('Y', 'U', 'Y', 'V');
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "fourcc"}));
    frame = nv12_frame();
    frame.fourcc = kFourccP010; // 8-bit P010 is not a format
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "bit_depth"}));
}

TEST(GpuDescriptor, RefusesNonZeroCropOrigin) {
    auto frame = nv12_frame();
    frame.visible = Rect{0, 8, 1920, 1072};
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::crop_unsupported, "crop_origin"}));
    frame.visible = Rect{2, 0, 1918, 1080};
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::crop_unsupported, "crop_origin"}));
}

TEST(GpuDescriptor, RefusesVisibleOutsideCoded) {
    auto frame = nv12_frame();
    frame.visible = Rect{0, 0, 1920, 1090};
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "visible_outside_coded"}));
}

TEST(GpuDescriptor, BoundsChecksEveryPlaneAgainstItsAllocation) {
    auto frame = nv12_frame();
    frame.planes[1].offset = 3317760 - 1920 * 544 + 1; // one byte past the end
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "plane_out_of_bounds"}));
    frame = nv12_frame();
    frame.planes[1].offset = std::numeric_limits<std::uint64_t>::max() - 10; // would wrap
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "plane_out_of_bounds"}));
    frame = nv12_frame();
    frame.planes[0].pitch = std::numeric_limits<std::uint32_t>::max();
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "plane_out_of_bounds"}));
}

TEST(GpuDescriptor, RefusesShortPitchAndOverlap) {
    auto frame = nv12_frame();
    frame.planes[1].pitch = 1900;
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "pitch"}));
    frame = nv12_frame();
    frame.planes[1].offset = 1920 * 1000; // inside the luma plane
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "planes_overlap"}));
}

TEST(GpuDescriptor, RefusesIdentityProblems) {
    auto frame = nv12_frame();
    frame.planes[1].fd = 8; // same allocation, another fd
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "shared_allocation_fd"}));
    frame = nv12_frame();
    frame.planes[0].allocation_id = 43;
    frame.planes[1].allocation_id = 43;
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "allocation_unknown"}));
    frame = nv12_frame();
    frame.planes[0].fd = -1;
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "plane_fd"}));
    frame = nv12_frame();
    frame.modifier = kModifierInvalid;
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "modifier"}));
    frame = nv12_frame();
    frame.plane_count = 1;
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "plane_count"}));
}

// Review P3-10: the same fd under two allocation IDs is a contradiction, not
// two allocations (the overlap check would otherwise be skipped).
TEST(GpuDescriptor, RefusesOneFdWithTwoAllocationIds) {
    auto frame = nv12_frame();
    frame.planes[1].allocation_id = 43;
    frame.planes[1].offset = 1920 * 100; // would overlap luma in the same allocation
    const std::array<AllocationInfo, 2> allocations{kAllocation, AllocationInfo{43, 3317760}};
    EXPECT_EQ(validate_descriptor(frame, allocations), (Refusal{GpuRefusal::invalid_descriptor, "fd_allocation_conflict"}));
}

TEST(GpuDescriptor, P010NeedsTwoBytesPerSample) {
    auto frame = nv12_frame();
    frame.fourcc = kFourccP010;
    frame.bit_depth = 10;
    // PM10's reported bytesperline (1920) is not a valid pitch (E3).
    EXPECT_EQ(check(frame), (Refusal{GpuRefusal::invalid_descriptor, "pitch"}));
    frame.planes[0].pitch = 3840;
    frame.planes[1].pitch = 3840;
    frame.planes[1].offset = 3840 * 1152;
    const AllocationInfo allocation{42, 3840ULL * (1152 + 576)};
    EXPECT_EQ(validate_descriptor(frame, std::span<const AllocationInfo>{&allocation, 1}), std::nullopt);
}

TEST(GpuDescriptor, SameLayoutIgnoresIdentityOnly) {
    auto a = nv12_frame();
    auto b = nv12_frame();
    b.identity.frame = 99;
    b.identity.buffer_index = 3;
    EXPECT_TRUE(same_layout(a, b));
    b.planes[1].offset += 64;
    EXPECT_FALSE(same_layout(a, b));
    b = nv12_frame();
    b.colour.matrix = ColourMatrix::bt601;
    EXPECT_FALSE(same_layout(a, b));
}

TEST(GpuColour, UnspecifiedIsADefinedCase) {
    const auto hd = resolve_colour(SignalledColour{}, 720);
    ASSERT_TRUE(hd.colour);
    EXPECT_EQ(hd.colour->matrix, ColourMatrix::bt709);
    EXPECT_EQ(hd.colour->range, ColourRange::limited);
    EXPECT_EQ(hd.colour->siting, ChromaSiting::left);
    EXPECT_TRUE(hd.colour->matrix_defaulted);
    EXPECT_TRUE(hd.colour->range_defaulted);
    const auto sd = resolve_colour(SignalledColour{}, 719);
    ASSERT_TRUE(sd.colour);
    EXPECT_EQ(sd.colour->matrix, ColourMatrix::bt601);
}

TEST(GpuColour, SignalledValuesWin) {
    SignalledColour signalled;
    signalled.matrix = ColourMatrix::bt601;
    signalled.range = ColourRange::full;
    signalled.siting = ChromaSiting::center;
    signalled.transfer = ColourTransfer::sdr;
    signalled.primaries = ColourPrimaries::bt709;
    const auto resolved = resolve_colour(signalled, 1080);
    ASSERT_TRUE(resolved.colour);
    EXPECT_EQ(resolved.colour->matrix, ColourMatrix::bt601);
    EXPECT_EQ(resolved.colour->range, ColourRange::full);
    EXPECT_EQ(resolved.colour->siting, ChromaSiting::center);
    EXPECT_FALSE(resolved.colour->matrix_defaulted);
    EXPECT_FALSE(resolved.colour->range_defaulted);
}

TEST(GpuColour, RefusesWhatSdrCannotExpress) {
    SignalledColour pq;
    pq.transfer = ColourTransfer::pq;
    EXPECT_EQ(resolve_colour(pq, 1080).refusal, (Refusal{GpuRefusal::colour_unsupported, "transfer"}));
    SignalledColour hlg;
    hlg.transfer = ColourTransfer::hlg;
    EXPECT_EQ(resolve_colour(hlg, 1080).refusal, (Refusal{GpuRefusal::colour_unsupported, "transfer"}));
    SignalledColour wide;
    wide.primaries = ColourPrimaries::bt2020;
    EXPECT_EQ(resolve_colour(wide, 1080).refusal, (Refusal{GpuRefusal::colour_unsupported, "primaries"}));
    SignalledColour matrix;
    matrix.matrix = ColourMatrix::bt2020;
    EXPECT_EQ(resolve_colour(matrix, 1080).refusal, (Refusal{GpuRefusal::colour_unsupported, "matrix"}));
    SignalledColour other;
    other.matrix = ColourMatrix::other;
    EXPECT_FALSE(resolve_colour(other, 1080).colour);
}

std::vector<PathStatus> statuses(bool zero_copy_runnable) {
    return {
        zero_copy_status(ZeroCopyInputs{zero_copy_runnable, std::nullopt, std::nullopt}),
        PathStatus{VideoPath::gpu_blit, false, false, Refusal{GpuRefusal::not_built, "pr5"}},
        PathStatus{VideoPath::gpu_upload, true, false, std::nullopt},
        PathStatus{VideoPath::nvdec_cpu, false, false, Refusal{GpuRefusal::runtime_missing, "nvv4l2decoder"}},
        PathStatus{VideoPath::software, true, true, std::nullopt},
    };
}

TEST(GpuVideoPath, NamedPathNeverFallsBack) {
    const auto all = statuses(false);
    const auto decision = decide_video_path(VideoPath::gpu_zero_copy, all);
    EXPECT_FALSE(decision.effective);
    EXPECT_EQ(decision.refusal, (Refusal{GpuRefusal::not_built, "build_switch_off"}));
    const auto nvdec = decide_video_path(VideoPath::nvdec_cpu, all);
    EXPECT_FALSE(nvdec.effective);
    EXPECT_EQ(nvdec.refusal->code, GpuRefusal::runtime_missing);
    const auto upload = decide_video_path(VideoPath::gpu_upload, all);
    EXPECT_EQ(upload.effective, VideoPath::gpu_upload);
}

TEST(GpuVideoPath, AutomaticTakesOnlyEligiblePathsAndRecordsEveryCause) {
    const auto zero_copy = decide_video_path(VideoPath::automatic, statuses(true));
    EXPECT_EQ(zero_copy.effective, VideoPath::gpu_zero_copy);
    EXPECT_TRUE(zero_copy.skipped.empty());

    const auto all = statuses(false);
    const auto decision = decide_video_path(VideoPath::automatic, all);
    EXPECT_EQ(decision.effective, VideoPath::software);
    ASSERT_EQ(decision.skipped.size(), 4U);
    EXPECT_EQ(decision.skipped[0].first, VideoPath::gpu_zero_copy);
    EXPECT_EQ(decision.skipped[0].second.code, GpuRefusal::not_built);
    EXPECT_EQ(decision.skipped[1].second.code, GpuRefusal::not_built);
    EXPECT_EQ(decision.skipped[2].second.code, GpuRefusal::not_eligible);
    EXPECT_EQ(decision.skipped[3].second.code, GpuRefusal::runtime_missing);
}

TEST(GpuVideoPath, AutomaticWithNothingRunnableIsRefused) {
    const auto decision = decide_video_path(VideoPath::automatic, std::span<const PathStatus>{});
    EXPECT_FALSE(decision.effective);
    EXPECT_EQ(decision.skipped.size(), kAutomaticRanking.size());
    ASSERT_TRUE(decision.refusal);
}

TEST(GpuVideoPath, ZeroCopyCausesInOrderAndEligibleOnlyWhenRunnable) {
    EXPECT_EQ(zero_copy_status({false, Refusal{GpuRefusal::runtime_missing, "device"}, std::nullopt}).refusal->code,
              GpuRefusal::not_built);
    EXPECT_EQ(zero_copy_status({true, Refusal{GpuRefusal::runtime_missing, "device"},
                                Refusal{GpuRefusal::layout_unqualified, "x"}})
                  .refusal->code,
              GpuRefusal::runtime_missing);
    EXPECT_EQ(zero_copy_status({true, std::nullopt, Refusal{GpuRefusal::layout_unqualified, "x"}}).refusal->code,
              GpuRefusal::layout_unqualified);
    const auto runnable = zero_copy_status({true, std::nullopt, std::nullopt});
    EXPECT_TRUE(runnable.runnable);
    EXPECT_TRUE(runnable.eligible_for_automatic);
    EXPECT_FALSE(zero_copy_status({true, std::nullopt, Refusal{GpuRefusal::layout_unqualified, "x"}})
                     .eligible_for_automatic);
}

TEST(GpuVideoPath, TheBackendSwitchIsOffByDefault) {
#if AA_ENABLE_GPU_V4L2
    EXPECT_TRUE(gpu_v4l2_backend_built());
#else
    EXPECT_FALSE(gpu_v4l2_backend_built()); // the CMake default
#endif
    EXPECT_EQ(video_path_name(VideoPath::gpu_zero_copy), "gpu_zero_copy");
    EXPECT_EQ(describe(Refusal{GpuRefusal::layout_unqualified, "fingerprint_changed"}),
              "layout_unqualified (cause fingerprint_changed)");
}

} // namespace
} // namespace aa::consumer::gpu
