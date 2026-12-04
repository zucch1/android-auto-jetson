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

// Replaces the first NAL of `type` in `au` with `nal` (header included).
std::vector<std::uint8_t> with_nal(VideoCodec codec, std::span<const std::uint8_t> au, unsigned type,
                                   const std::vector<std::uint8_t>& nal) {
    std::vector<std::uint8_t> out{au.begin(), au.end()};
    for (std::size_t at = 0; at + 3 < out.size(); ++at) {
        if (out[at] != 0 || out[at + 1] != 0 || out[at + 2] != 1) {
            continue;
        }
        const std::size_t begin = at + 3;
        const unsigned found = codec == VideoCodec::h264 ? out[begin] & 0x1fU : (out[begin] >> 1U) & 0x3fU;
        if (found != type) {
            continue;
        }
        std::size_t end = begin;
        while (end + 2 < out.size() && !(out[end] == 0 && out[end + 1] == 0 && out[end + 2] <= 1)) {
            ++end;
        }
        if (end + 2 >= out.size()) {
            end = out.size();
        }
        out.erase(out.begin() + static_cast<std::ptrdiff_t>(begin), out.begin() + static_cast<std::ptrdiff_t>(end));
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(begin), nal.begin(), nal.end());
        return out;
    }
    ADD_FAILURE() << "no NAL of type " << type;
    return out;
}

// Self-configuring means the slices' own chain is in the AU, not merely that
// sets of each kind are.
TEST(Bitstream, SlicesMustReferenceParameterSetsTheAccessUnitCarries) {
    const KnownIdr* avc = find_known_idr(VideoCodec::h264, 8, 1280, 720);
    const auto good = inspect_access_unit(VideoCodec::h264, avc->access_unit);
    EXPECT_TRUE(good.references_resolved);
    const std::uint8_t pps_header = good.parameter_sets.back().front();
    // H.264 PPS: ue(pps_id) ue(sps_id), stop bit. "010 1 1" and "1 010 1".
    for (const std::uint8_t ids : {std::uint8_t{0x58}, std::uint8_t{0xa8}}) {
        const auto au = with_nal(VideoCodec::h264, avc->access_unit, 8, {pps_header, ids});
        const auto info = inspect_access_unit(VideoCodec::h264, au);
        ASSERT_FALSE(info.error);
        EXPECT_TRUE(info.has_sps && info.has_pps && info.random_access);
        EXPECT_FALSE(info.references_resolved) << int{ids};
        EXPECT_FALSE(info.self_configuring(VideoCodec::h264)) << int{ids};
    }
    const KnownIdr* hevc = find_known_idr(VideoCodec::h265, 8, 1280, 720);
    const auto original = inspect_access_unit(VideoCodec::h265, hevc->access_unit);
    EXPECT_TRUE(original.references_resolved);
    ASSERT_EQ(original.parameter_sets.size(), 3U);
    // Another VPS ID than the SPS references: the four bits after the header.
    auto vps = original.parameter_sets[0];
    vps[2] ^= 0x10;
    const auto other_vps = inspect_access_unit(VideoCodec::h265, with_nal(VideoCodec::h265, hevc->access_unit, 32, vps));
    EXPECT_TRUE(other_vps.has_vps);
    EXPECT_FALSE(other_vps.self_configuring(VideoCodec::h265));
    // A PPS under another ID than the slices use: ue(1) ue(0), stop bit.
    const auto other_pps = inspect_access_unit(
        VideoCodec::h265,
        with_nal(VideoCodec::h265, hevc->access_unit, 34, {original.parameter_sets[2][0], original.parameter_sets[2][1], 0x58}));
    EXPECT_TRUE(other_pps.has_pps);
    EXPECT_FALSE(other_pps.self_configuring(VideoCodec::h265));
}

// The Annex-B NAL units of `au`, header first.
std::vector<std::vector<std::uint8_t>> nals_of(std::span<const std::uint8_t> au) {
    std::vector<std::vector<std::uint8_t>> result;
    std::size_t begin = 0;
    for (std::size_t at = 0; at + 2 < au.size(); ++at) {
        if (au[at] != 0 || au[at + 1] != 0 || au[at + 2] != 1) {
            continue;
        }
        if (begin != 0) {
            std::size_t end = at;
            while (end > begin && au[end - 1] == 0) {
                --end;
            }
            result.emplace_back(au.begin() + static_cast<std::ptrdiff_t>(begin),
                                au.begin() + static_cast<std::ptrdiff_t>(end));
        }
        begin = at + 3;
        at += 2;
    }
    result.emplace_back(au.begin() + static_cast<std::ptrdiff_t>(begin), au.end());
    return result;
}

std::vector<std::uint8_t> joined(const std::vector<std::vector<std::uint8_t>>& nals) {
    std::vector<std::uint8_t> au;
    for (const auto& nal : nals) {
        au.insert(au.end(), {0, 0, 0, 1});
        au.insert(au.end(), nal.begin(), nal.end());
    }
    return au;
}

TEST(Bitstream, ALaterDefinitionOfAnIdReplacesTheEarlierOne) {
    const KnownIdr* idr = find_known_idr(VideoCodec::h264, 8, 1280, 720);
    auto nals = nals_of(idr->access_unit);
    ASSERT_EQ(nals.size(), 3U); // SPS, PPS, IDR slice
    auto other = nals[1];
    other.back() ^= 0x01;
    const auto info = inspect_access_unit(VideoCodec::h264, joined({nals[0], other, nals[1], nals[2]}));
    EXPECT_TRUE(info.self_configuring(VideoCodec::h264));
    EXPECT_EQ(info.parameter_sets, (std::vector<std::vector<std::uint8_t>>{nals[0], nals[1]}));
}

TEST(Bitstream, SetsADecoderWouldSkipOrThatComeTooEarlyProveNothing) {
    const KnownIdr* avc = find_known_idr(VideoCodec::h264, 8, 1280, 720);
    const auto h264 = nals_of(avc->access_unit);
    ASSERT_EQ(h264.size(), 3U);
    auto forbidden = h264[1];
    forbidden[0] |= 0x80;
    EXPECT_FALSE(inspect_access_unit(VideoCodec::h264, joined({h264[0], forbidden, h264[2]})).references_resolved);
    EXPECT_FALSE(inspect_access_unit(VideoCodec::h264, joined({h264[1], h264[0], h264[2]})).references_resolved);
    const KnownIdr* hevc = find_known_idr(VideoCodec::h265, 8, 1280, 720);
    const auto h265 = nals_of(hevc->access_unit);
    ASSERT_GE(h265.size(), 4U); // VPS, SPS, PPS, slices
    EXPECT_TRUE(inspect_access_unit(VideoCodec::h265, joined(h265)).references_resolved);
    for (const std::size_t set : {std::size_t{0}, std::size_t{1}, std::size_t{2}, std::size_t{3}}) {
        for (const int damage : {0, 1, 2}) {
            auto nals = h265;
            if (damage == 0) {
                nals[set][1] |= 0x08; // nuh_layer_id 1
            } else if (damage == 1) {
                nals[set][1] &= static_cast<std::uint8_t>(~0x07U); // nuh_temporal_id_plus1 0
            } else {
                nals[set][0] |= 0x80;
            }
            EXPECT_FALSE(inspect_access_unit(VideoCodec::h265, joined(nals)).references_resolved)
                << set << ' ' << damage;
        }
    }
    auto early = h265;
    std::swap(early[0], early[1]); // the SPS ahead of its VPS
    std::swap(early[1], early[2]); // and the PPS ahead of the VPS too
    EXPECT_FALSE(inspect_access_unit(VideoCodec::h265, joined(early)).references_resolved);
    auto before = h265;
    std::swap(before[1], before[2]); // the PPS ahead of its SPS
    EXPECT_FALSE(inspect_access_unit(VideoCodec::h265, joined(before)).references_resolved);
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
