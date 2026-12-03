// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/Bitstream.hpp>
#include <aa/consumer/gpu/KnownFrame.hpp>

#include <gtest/gtest.h>

#include <set>
#include <vector>

namespace aa::consumer::gpu {
namespace {

using protocol::VideoCodec;

TEST(Bitstream, EveryKnownIdrIsASelfConfiguringIdrOfItsClass) {
    ASSERT_EQ(known_idrs().size(), 8U);
    for (const KnownIdr& idr : known_idrs()) {
        SCOPED_TRACE(testing::Message() << static_cast<int>(idr.codec) << ' ' << idr.width << 'x' << idr.height);
        const AccessUnitInfo info = inspect_access_unit(idr.codec, idr.access_unit);
        ASSERT_FALSE(info.error) << *info.error;
        EXPECT_TRUE(info.has_picture);
        EXPECT_TRUE(info.random_access);
        EXPECT_TRUE(info.self_configuring(idr.codec));
        ASSERT_TRUE(info.sequence);
        EXPECT_EQ(info.sequence->visible, (Rect{0, 0, idr.width, idr.height}));
        EXPECT_GE(info.sequence->coded_width, idr.width);
        EXPECT_GE(info.sequence->coded_height, idr.height);
        EXPECT_EQ(info.sequence->bit_depth, 8);
        EXPECT_EQ(info.sequence->colour.matrix, ColourMatrix::bt709);
        EXPECT_EQ(info.sequence->colour.range, ColourRange::limited);
    }
}

TEST(Bitstream, H264CodedSizeAndCrop) {
    const KnownIdr* idr = find_known_idr(VideoCodec::h264, 8, 1920, 1080);
    ASSERT_NE(idr, nullptr);
    const auto info = inspect_access_unit(VideoCodec::h264, idr->access_unit);
    ASSERT_TRUE(info.sequence);
    EXPECT_EQ(info.sequence->coded_width, 1920U);
    EXPECT_EQ(info.sequence->coded_height, 1088U);
    EXPECT_EQ(info.sequence->profile_idc, 66); // constrained baseline
}

TEST(Bitstream, SliceOnlyAccessUnits) {
    const std::vector<std::uint8_t> p{0, 0, 0, 1, 0x41, 0x9a, 0x00};
    const auto info = inspect_access_unit(VideoCodec::h264, p);
    EXPECT_TRUE(info.has_picture);
    EXPECT_FALSE(info.random_access);
    EXPECT_FALSE(info.self_configuring(VideoCodec::h264));
    EXPECT_FALSE(info.sequence);
    const std::vector<std::uint8_t> trail{0, 0, 1, 0x02, 0x01, 0xd0};
    const auto hevc = inspect_access_unit(VideoCodec::h265, trail);
    EXPECT_TRUE(hevc.has_picture);
    EXPECT_FALSE(hevc.random_access);
}

TEST(Bitstream, ParameterSetsAreCollectedWithoutStartCodeZeros) {
    const std::vector<std::uint8_t> au{0, 0, 0, 1, 0x68, 0xce, 0x38, 0x80, 0, 0, 0, 0, 1, 0x65, 0x88};
    const auto info = inspect_access_unit(VideoCodec::h264, au);
    ASSERT_EQ(info.parameter_sets.size(), 1U);
    EXPECT_EQ(info.parameter_sets[0], (std::vector<std::uint8_t>{0x68, 0xce, 0x38, 0x80}));
    EXPECT_TRUE(info.has_pps);
    EXPECT_TRUE(info.random_access);
    const KnownIdr* idr = find_known_idr(VideoCodec::h265, 8, 1280, 720);
    const auto hevc = inspect_access_unit(VideoCodec::h265, idr->access_unit);
    std::set<unsigned> types;
    for (const auto& set : hevc.parameter_sets) {
        types.insert((set.front() >> 1U) & 0x3fU);
    }
    EXPECT_EQ(types, (std::set<unsigned>{32, 33, 34}));
}

TEST(Bitstream, TruncatedOrForeignInputIsAnError) {
    const std::vector<std::uint8_t> cut{0, 0, 1, 0x67, 0x42};
    EXPECT_TRUE(inspect_access_unit(VideoCodec::h264, cut).error);
    const std::vector<std::uint8_t> hevc_cut{0, 0, 1, 0x42, 0x01, 0x01};
    EXPECT_TRUE(inspect_access_unit(VideoCodec::h265, hevc_cut).error);
    EXPECT_TRUE(inspect_access_unit(VideoCodec::vp9, cut).error);
    const std::vector<std::uint8_t> empty;
    EXPECT_FALSE(inspect_access_unit(VideoCodec::h264, empty).has_picture);
}

} // namespace
} // namespace aa::consumer::gpu
