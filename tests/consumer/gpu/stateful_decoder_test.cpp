// SPDX-License-Identifier: GPL-3.0-or-later
// StatefulDecoder against the mock decoder: the input-mode controls
// (docs/gpu-video.md §8 "Decoder input mode") and the one-unit-per-buffer rule
// that complete-frame mode depends on.
#include "MockDecoder.hpp"
#include "StatefulDecoder.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

namespace aa::consumer::gpu {
namespace {

using protocol::VideoCodec;
using test::MockDecoder;
using v4l2::ControlResult;
using v4l2::Io;
using v4l2::StatefulDecoder;

std::unique_ptr<StatefulDecoder> open_on(const std::shared_ptr<MockDecoder>& mock, v4l2::InputMode mode,
                                         std::size_t output_bytes = 64U * 1024U) {
    auto opened = StatefulDecoder::open(mock, "/dev/null", VideoCodec::h264, 4, output_bytes, mode);
    if (!std::holds_alternative<std::unique_ptr<StatefulDecoder>>(opened)) {
        ADD_FAILURE() << describe(std::get<Refusal>(opened));
        return nullptr;
    }
    return std::move(std::get<std::unique_ptr<StatefulDecoder>>(opened));
}

TEST(StatefulDecoderInputMode, BothControlsAreSetAsExtendedCodecControlsBeforeTheBuffers) {
    // The mock takes S_EXT_CTRLS only between S_FMT(OUTPUT) and REQBUFS(OUTPUT).
    auto mock = std::make_shared<MockDecoder>(test::MockKnobs{.accepts_input_mode = true});
    const auto decoder = open_on(mock, {true, true});
    ASSERT_NE(decoder, nullptr);
    EXPECT_EQ(decoder->input_mode().complete_frames, ControlResult::applied);
    EXPECT_EQ(decoder->input_mode().disable_dpb, ControlResult::applied);
    const std::vector<std::pair<std::uint32_t, std::int32_t>> expected{{test::kMockCompleteFrameControl, 0},
                                                                       {test::kMockDisableDpbControl, 1}};
    EXPECT_EQ(mock->controls_set(), expected);
    EXPECT_EQ(mock->controls_refused(), 0U);
}

TEST(StatefulDecoderInputMode, TheReorderBufferStaysForAStreamThatMayReorder) {
    auto mock = std::make_shared<MockDecoder>(test::MockKnobs{.accepts_input_mode = true});
    const auto decoder = open_on(mock, {true, false});
    ASSERT_NE(decoder, nullptr);
    EXPECT_EQ(decoder->input_mode().complete_frames, ControlResult::applied);
    EXPECT_EQ(decoder->input_mode().disable_dpb, ControlResult::not_requested);
    const std::vector<std::pair<std::uint32_t, std::int32_t>> expected{{test::kMockCompleteFrameControl, 0}};
    EXPECT_EQ(mock->controls_set(), expected);
}

TEST(StatefulDecoderInputMode, RefusedControlsAreRecordedAndTheOpenSucceeds) {
    auto mock = std::make_shared<MockDecoder>(); // refuses both, as another decoder might
    const auto decoder = open_on(mock, {true, true});
    ASSERT_NE(decoder, nullptr);
    EXPECT_EQ(decoder->input_mode().complete_frames, ControlResult::refused);
    EXPECT_EQ(decoder->input_mode().complete_frames_errno, EINVAL);
    EXPECT_EQ(decoder->input_mode().disable_dpb, ControlResult::refused);
    EXPECT_EQ(mock->controls_refused(), 2U);

    auto partial = std::make_shared<MockDecoder>(test::MockKnobs{.accepts_input_mode = true, .refuses_dpb = true});
    const auto second = open_on(partial, {true, true});
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->input_mode().complete_frames, ControlResult::applied);
    EXPECT_EQ(second->input_mode().disable_dpb, ControlResult::refused);

    // The inverse: complete frames refused, the DPB control still asked and taken.
    auto inverse = std::make_shared<MockDecoder>(
        test::MockKnobs{.accepts_input_mode = true, .refuses_complete_frames = true});
    const auto third = open_on(inverse, {true, true});
    ASSERT_NE(third, nullptr);
    EXPECT_EQ(third->input_mode().complete_frames, ControlResult::refused);
    EXPECT_EQ(third->input_mode().complete_frames_errno, EINVAL);
    EXPECT_EQ(third->input_mode().disable_dpb, ControlResult::applied);
    const std::vector<std::pair<std::uint32_t, std::int32_t>> taken{{test::kMockDisableDpbControl, 1}};
    EXPECT_EQ(inverse->controls_set(), taken);
}

TEST(StatefulDecoderInputMode, NothingIsAskedWhenNothingIsRequested) {
    auto mock = std::make_shared<MockDecoder>(test::MockKnobs{.accepts_input_mode = true});
    const auto decoder = open_on(mock, {false, false});
    ASSERT_NE(decoder, nullptr);
    EXPECT_EQ(decoder->input_mode().complete_frames, ControlResult::not_requested);
    EXPECT_TRUE(mock->controls_set().empty());
    EXPECT_EQ(mock->controls_refused(), 0U);
}

// Complete-frame mode decodes an access unit split over two OUTPUT buffers into
// wrong pixels without an error (measured, §8): one queue_output() call is
// exactly one buffer holding exactly the bytes given, and a unit that does not
// fit is refused whole, never split.
TEST(StatefulDecoderInputMode, EachUnitGoesIntoExactlyOneOutputBufferAndIsNeverSplit) {
    auto mock = std::make_shared<MockDecoder>(test::MockKnobs{.accepts_input_mode = true});
    const auto decoder = open_on(mock, {true, true}, 4096);
    ASSERT_NE(decoder, nullptr);
    const std::vector<std::uint8_t> sets_only{0, 0, 0, 1, 0x68, 0xce, 0x38, 0x80};
    const std::vector<std::uint8_t> delimiter{0, 0, 0, 1, 0x09, 0xf0};
    std::vector<std::uint8_t> large(4096);
    std::iota(large.begin(), large.end(), std::uint8_t{0});
    const std::vector<std::vector<std::uint8_t>> units{sets_only, delimiter, large};
    std::uint64_t id = 16;
    for (const auto& unit : units) {
        ASSERT_EQ(decoder->queue_output(unit, id++), Io::ok);
    }
    EXPECT_EQ(mock->output_payloads(), units);
    EXPECT_EQ(decoder->outputs_queued(), units.size());

    std::vector<std::uint8_t> oversized(4097, 0x11);
    EXPECT_EQ(decoder->queue_output(oversized, id), Io::failed);
    EXPECT_EQ(decoder->last_error(), "access_unit_exceeds_output_buffer");
    EXPECT_EQ(mock->output_payloads(), units); // nothing of it was queued
    EXPECT_EQ(decoder->outputs_queued(), units.size());
}

} // namespace
} // namespace aa::consumer::gpu
