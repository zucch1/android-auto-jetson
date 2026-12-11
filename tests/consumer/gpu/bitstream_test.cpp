// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/Bitstream.hpp>
#include <aa/consumer/gpu/KnownFrame.hpp>

#include "SpsWriter.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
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

// RBSP bits, written out as a NAL unit with stop bit and emulation prevention.
class NalWriter final {
public:
    NalWriter& bit(bool value) {
        written_.push_back(value);
        return *this;
    }
    NalWriter& bits(std::uint64_t value, unsigned width) {
        for (unsigned i = width; i-- > 0;) {
            bit(((value >> i) & 1U) != 0);
        }
        return *this;
    }
    NalWriter& repeat(bool value, unsigned count) {
        written_.insert(written_.end(), count, value);
        return *this;
    }
    NalWriter& ue(std::uint32_t value) {
        const std::uint64_t code = std::uint64_t{value} + 1;
        const auto width = static_cast<unsigned>(std::bit_width(code));
        return repeat(false, width - 1).bits(code, width);
    }
    [[nodiscard]] std::vector<std::uint8_t> nal(std::vector<std::uint8_t> out) const {
        auto rbsp = written_;
        rbsp.push_back(true); // rbsp_stop_one_bit
        rbsp.resize((rbsp.size() + 7) / 8 * 8);
        unsigned zeros = 0;
        for (std::size_t at = 0; at < rbsp.size(); at += 8) {
            unsigned byte = 0;
            for (std::size_t i = at; i < at + 8; ++i) {
                byte = (byte << 1U) | (rbsp[i] ? 1U : 0U);
            }
            if (zeros >= 2 && byte <= 3) {
                out.push_back(3);
                zeros = 0;
            }
            out.push_back(static_cast<std::uint8_t>(byte));
            zeros = byte == 0 ? zeros + 1 : 0;
        }
        return out;
    }

private:
    std::vector<bool> written_;
};

// The 720p known IDR's sets, and hand-written PPS and slice headers around them.
struct Headers final {
    explicit Headers(VideoCodec c) : codec(c), h264(c == VideoCodec::h264) {
        original = nals_of(find_known_idr(codec, 8, 1280, 720)->access_unit);
        const auto& slice_nal = original.at(h264 ? 2 : 3);
        slice_header.assign(slice_nal.begin(), slice_nal.begin() + (h264 ? 1 : 2));
        const auto& pps_nal = original.at(h264 ? 1 : 2);
        pps_header.assign(pps_nal.begin(), pps_nal.begin() + (h264 ? 1 : 2));
    }
    [[nodiscard]] std::vector<std::uint8_t> vps() const { return original.at(0); } // H.265 only
    // The known SPS under another seq_parameter_set_id.
    [[nodiscard]] std::vector<std::uint8_t> sps(std::uint32_t id) const {
        const auto& nal = original.at(h264 ? 0 : 1);
        const std::size_t header = h264 ? 1 : 2;
        std::vector<bool> bits;
        unsigned zeros = 0;
        for (std::size_t at = header; at < nal.size(); ++at) {
            if (zeros >= 2 && nal[at] == 3) {
                zeros = 0;
                continue;
            }
            for (unsigned i = 8; i-- > 0;) {
                bits.push_back(((unsigned{nal[at]} >> i) & 1U) != 0);
            }
            zeros = nal[at] == 0 ? zeros + 1 : 0;
        }
        if (!h264) {
            EXPECT_EQ((nal[2] >> 1U) & 7U, 0U); // one sub-layer: a 96-bit profile_tier_level
        }
        const std::size_t id_at = sps_id_bit();
        EXPECT_TRUE(bits.at(id_at)); // the known SPS has ID 0, a single one bit
        std::size_t stop = bits.size() - 1;
        while (!bits[stop]) {
            --stop;
        }
        NalWriter writer;
        for (std::size_t at = 0; at < id_at; ++at) {
            writer.bit(bits[at]);
        }
        writer.ue(id);
        for (std::size_t at = id_at + 1; at < stop; ++at) {
            writer.bit(bits[at]);
        }
        return writer.nal({nal.begin(), nal.begin() + static_cast<std::ptrdiff_t>(header)});
    }
    // Bits of the SPS RBSP ahead of seq_parameter_set_id.
    [[nodiscard]] std::size_t sps_id_bit() const { return h264 ? 24 : 4 + 3 + 1 + 96; }
    [[nodiscard]] std::vector<std::uint8_t> pps(std::uint32_t id, std::uint32_t sps_id) const {
        return NalWriter{}.ue(id).ue(sps_id).nal(pps_header);
    }
    // The slice header fields ahead of the PPS ID.
    [[nodiscard]] NalWriter slice_start(bool first = true) const {
        NalWriter writer;
        if (h264) {
            writer.ue(first ? 0 : 40).ue(7); // first_mb_in_slice, slice_type I
        } else {
            writer.bit(first).bit(false); // first_slice_segment, no_output_of_prior_pics (IRAP)
        }
        return writer;
    }
    [[nodiscard]] std::vector<std::uint8_t> slice(std::uint32_t pps_id, bool first = true) const {
        return slice_start(first).ue(pps_id).nal(slice_header);
    }
    // The VPS (H.265) and the SPS under each of `sps_ids`.
    [[nodiscard]] std::vector<std::vector<std::uint8_t>> sequence_sets(
        std::initializer_list<std::uint32_t> sps_ids = {0}) const {
        std::vector<std::vector<std::uint8_t>> nals;
        if (!h264) {
            nals.push_back(vps());
        }
        for (const std::uint32_t id : sps_ids) {
            nals.push_back(sps(id));
        }
        return nals;
    }

    VideoCodec codec;
    bool h264;
    std::vector<std::vector<std::uint8_t>> original;
    std::vector<std::uint8_t> slice_header;
    std::vector<std::uint8_t> pps_header;
};

std::vector<std::vector<std::uint8_t>> plus(std::vector<std::vector<std::uint8_t>> nals,
                                            std::initializer_list<std::vector<std::uint8_t>> more) {
    nals.insert(nals.end(), more);
    return nals;
}

// From a buffer of exactly the AU's size, so a sanitizer sees any read past it.
AccessUnitInfo inspect_exact(VideoCodec codec, const std::vector<std::uint8_t>& au) {
    const auto exact = std::make_unique<std::uint8_t[]>(au.size());
    std::copy(au.begin(), au.end(), exact.get());
    return inspect_access_unit(codec, {exact.get(), au.size()});
}

bool resolves(VideoCodec codec, const std::vector<std::vector<std::uint8_t>>& nals) {
    return inspect_exact(codec, joined(nals)).references_resolved;
}

constexpr std::array kCodecs{VideoCodec::h264, VideoCodec::h265};

TEST(Bitstream, SlicesUnderTwoPpsOfOneSpsResolve) {
    for (const VideoCodec codec : kCodecs) {
        SCOPED_TRACE(static_cast<int>(codec));
        const Headers h{codec};
        const auto au = plus(h.sequence_sets(), {h.pps(0, 0), h.pps(1, 0), h.slice(0), h.slice(1, false)});
        const auto info = inspect_exact(codec, joined(au));
        ASSERT_FALSE(info.error) << *info.error;
        EXPECT_TRUE(info.references_resolved);
        EXPECT_TRUE(info.self_configuring(codec));
        EXPECT_EQ(info.parameter_sets.size(), h.h264 ? 3U : 4U);
        EXPECT_EQ(info.sequence, inspect_access_unit(codec, joined(h.original)).sequence);
        // Each slice needs its own PPS.
        for (const std::uint32_t only : {0U, 1U}) {
            EXPECT_FALSE(resolves(codec, plus(h.sequence_sets(), {h.pps(only, 0), h.slice(0), h.slice(1, false)})))
                << only;
        }
    }
}

TEST(Bitstream, SlicesUnderTwoPpsOfTwoSpsNeedBothSps) {
    for (const VideoCodec codec : kCodecs) {
        SCOPED_TRACE(static_cast<int>(codec));
        const Headers h{codec};
        EXPECT_EQ(h.sps(0), h.original.at(h.h264 ? 0 : 1)); // the rewrite is faithful
        const auto tail = {h.pps(0, 0), h.pps(1, 1), h.slice(0), h.slice(1, false)};
        const auto info = inspect_exact(codec, joined(plus(h.sequence_sets({0, 1}), tail)));
        ASSERT_FALSE(info.error) << *info.error;
        EXPECT_TRUE(info.references_resolved);
        EXPECT_TRUE(info.self_configuring(codec));
        EXPECT_EQ(info.parameter_sets.size(), h.h264 ? 4U : 5U);
        for (const std::uint32_t only : {0U, 1U}) {
            const auto missing = inspect_exact(codec, joined(plus(h.sequence_sets({only}), tail)));
            ASSERT_FALSE(missing.error) << *missing.error;
            EXPECT_TRUE(missing.has_sps) << only;
            EXPECT_FALSE(missing.references_resolved) << only;
            EXPECT_FALSE(missing.self_configuring(codec)) << only;
        }
    }
}

TEST(Bitstream, ATruncatedSliceHeaderProvesNothing) {
    for (const VideoCodec codec : kCodecs) {
        SCOPED_TRACE(static_cast<int>(codec));
        const Headers h{codec};
        const std::uint32_t id = h.h264 ? 200 : 63; // an ID that spans a byte boundary
        const auto sets = plus(h.sequence_sets(), {h.pps(0, 0), h.pps(id, 0)});
        const auto whole = h.slice(id);
        ASSERT_TRUE(resolves(codec, plus(sets, {whole})));
        for (std::size_t length = h.slice_header.size(); length < whole.size(); ++length) {
            const std::vector<std::uint8_t> cut{whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(length)};
            EXPECT_FALSE(resolves(codec, plus(sets, {cut}))) << length;
            EXPECT_FALSE(resolves(codec, plus(sets, {h.slice(0), cut}))) << length; // one bad slice is enough
            EXPECT_FALSE(resolves(codec, plus(sets, {cut, h.slice(0, false)}))) << length;
        }
    }
}

// Zero bytes between NAL units (here the first byte of a four-byte start code)
// are not part of the header: they must not complete a cut Exp-Golomb code.
TEST(Bitstream, ZerosAfterACutHeaderDoNotCompleteIt) {
    for (const VideoCodec codec : kCodecs) {
        SCOPED_TRACE(static_cast<int>(codec));
        const Headers h{codec};
        // A slice cut inside its PPS ID, which zeros would turn into `slice_id`.
        const std::uint32_t slice_id = h.h264 ? 1 : 31;
        auto slice = h.slice_header;
        if (h.h264) {
            slice.push_back(0x99); // "1", "00110" (slice_type), "01" of "010"
        } else {
            slice.push_back(0x81); // flags "10", "000001" of ue(31)
        }
        const auto sets = plus(h.sequence_sets(), {h.pps(0, 0), h.pps(slice_id, 0)});
        EXPECT_FALSE(resolves(codec, plus(sets, {slice})));
        EXPECT_FALSE(resolves(codec, plus(sets, {slice, h.slice(0, false)})));
        auto padded = joined(plus(sets, {slice}));
        padded.insert(padded.end(), 3, 0);
        EXPECT_FALSE(inspect_exact(codec, padded).references_resolved);
        // A PPS cut inside its SPS ID: pps_id 3, "001" of ue(3).
        auto pps = h.pps_header;
        pps.push_back(0x21);
        EXPECT_FALSE(resolves(codec, plus(h.sequence_sets({3}), {pps, h.slice(3)})));
    }
}

TEST(Bitstream, ATruncatedPpsProvesNothing) {
    for (const VideoCodec codec : kCodecs) {
        SCOPED_TRACE(static_cast<int>(codec));
        const Headers h{codec};
        const std::uint32_t id = h.h264 ? 200 : 63;
        const auto sets = h.sequence_sets({3});
        const auto whole = h.pps(id, 3);
        ASSERT_TRUE(resolves(codec, plus(sets, {whole, h.slice(id)})));
        for (std::size_t length = h.pps_header.size(); length < whole.size(); ++length) {
            const std::vector<std::uint8_t> cut{whole.begin(), whole.begin() + static_cast<std::ptrdiff_t>(length)};
            EXPECT_FALSE(resolves(codec, plus(sets, {cut, h.slice(id)}))) << length;
            EXPECT_FALSE(resolves(codec, plus(sets, {h.slice(id), cut}))) << length;
        }
    }
}

TEST(Bitstream, APpsWithAnOutOfRangeIdProvesNothing) {
    for (const VideoCodec codec : kCodecs) {
        SCOPED_TRACE(static_cast<int>(codec));
        const Headers h{codec};
        const std::uint32_t sps_limit = h.h264 ? 32 : 16;
        for (const std::uint32_t sps_id : {sps_limit, 1000U, 0xfffffffeU}) {
            SCOPED_TRACE(sps_id);
            EXPECT_FALSE(resolves(codec, plus(h.sequence_sets(), {h.pps(0, sps_id), h.slice(0)})));
            // Not even behind an SPS that claims the same ID.
            EXPECT_FALSE(resolves(codec, plus(h.sequence_sets({sps_id}), {h.pps(0, sps_id), h.slice(0)})));
            // And as a redefinition it withdraws the good PPS.
            EXPECT_FALSE(resolves(codec, plus(h.sequence_sets(), {h.pps(0, 0), h.pps(0, sps_id), h.slice(0)})));
        }
        const std::uint32_t pps_limit = h.h264 ? 256 : 64;
        EXPECT_TRUE(resolves(codec, plus(h.sequence_sets(), {h.pps(pps_limit - 1, 0), h.slice(pps_limit - 1)})));
        EXPECT_FALSE(resolves(codec, plus(h.sequence_sets(), {h.pps(pps_limit, 0), h.slice(pps_limit)})));
    }
}

TEST(Bitstream, OverlongExpGolombCodesAreRejected) {
    for (const VideoCodec codec : kCodecs) {
        SCOPED_TRACE(static_cast<int>(codec));
        const Headers h{codec};
        const auto good = plus(h.sequence_sets(), {h.pps(0, 0)});
        for (const unsigned zeros : {32U, 33U, 64U, 4096U}) {
            SCOPED_TRACE(zeros);
            const auto garbage = [zeros](NalWriter writer, const std::vector<std::uint8_t>& header) {
                return writer.repeat(false, zeros).repeat(true, 64).nal(header);
            };
            // In every Exp-Golomb field of the slice header.
            std::vector<std::vector<std::uint8_t>> slices{garbage(h.slice_start(), h.slice_header)};
            if (h.h264) {
                slices.push_back(garbage(NalWriter{}, h.slice_header));         // first_mb_in_slice
                slices.push_back(garbage(NalWriter{}.ue(0), h.slice_header));   // slice_type
            }
            for (const auto& slice : slices) {
                EXPECT_FALSE(resolves(codec, plus(good, {slice})));
                EXPECT_FALSE(resolves(codec, plus(good, {h.slice(0), slice})));
            }
            // As the PPS ID and as the SPS ID of a PPS.
            for (const auto& pps : {garbage(NalWriter{}, h.pps_header), garbage(NalWriter{}.ue(0), h.pps_header)}) {
                EXPECT_FALSE(resolves(codec, plus(h.sequence_sets(), {pps, h.slice(0)})));
            }
            // As the SPS ID of the SPS itself, behind the fields ahead of it.
            NalWriter writer;
            if (h.h264) {
                writer.bits(66, 8).bits(0, 8).bits(31, 8); // profile, constraints, level
            } else {
                writer.bits(0, 4).bits(0, 3).bit(true); // VPS ID, sub-layers, nesting
                for (unsigned i = 0; i < 12; ++i) {
                    writer.bits(1, 8); // profile_tier_level, only skipped over
                }
            }
            auto nals = h.sequence_sets();
            nals.back() = garbage(writer, {nals.back().begin(), nals.back().begin() + (h.h264 ? 1 : 2)});
            const auto info = inspect_exact(codec, joined(plus(nals, {h.pps(0, 0), h.slice(0)})));
            EXPECT_TRUE(info.error);
            EXPECT_FALSE(info.references_resolved);
        }
    }
}

TEST(Bitstream, AnIncompleteNalHeaderProvesNothing) {
    for (const VideoCodec codec : kCodecs) {
        SCOPED_TRACE(static_cast<int>(codec));
        const Headers h{codec};
        const auto idr = joined(h.original);
        ASSERT_TRUE(inspect_exact(codec, idr).self_configuring(codec));
        // A start code with nothing behind it and, H.265, with half a header.
        std::vector<std::vector<std::uint8_t>> empties{{0, 0, 1}, {0, 0, 0, 1}};
        if (!h.h264) {
            empties.push_back({0, 0, 1, 0x26});
        }
        for (const auto& empty : empties) {
            SCOPED_TRACE(testing::PrintToString(empty));
            // Followed only by the end of the AU, or by trailing zeros.
            for (const std::size_t zeros : {0U, 1U, 2U, 5U}) {
                auto au = idr;
                au.insert(au.end(), empty.begin(), empty.end());
                au.insert(au.end(), zeros, 0);
                const auto appended = inspect_exact(codec, au);
                EXPECT_TRUE(appended.random_access);
                EXPECT_FALSE(appended.references_resolved) << zeros;
                EXPECT_FALSE(appended.self_configuring(codec)) << zeros;
            }
            // Followed by a three- or four-byte start code (`joined` writes four).
            for (const std::ptrdiff_t skipped : {1, 0}) {
                auto au = empty;
                au.insert(au.end(), idr.begin() + skipped, idr.end());
                const auto prefixed = inspect_exact(codec, au);
                EXPECT_TRUE(prefixed.random_access);
                EXPECT_FALSE(prefixed.references_resolved) << skipped;
                EXPECT_FALSE(prefixed.self_configuring(codec)) << skipped;
            }
        }
        // Four-byte start codes everywhere and zeros at the end add no NAL.
        auto trailed = idr;
        trailed.insert(trailed.end(), 5, 0);
        EXPECT_TRUE(inspect_exact(codec, trailed).self_configuring(codec));
        // Zero padding behind a whole NAL is not another NAL.
        std::vector<std::uint8_t> padded;
        for (const auto& nal : h.original) {
            padded.insert(padded.end(), {0, 0, 0, 0, 0, 1});
            padded.insert(padded.end(), nal.begin(), nal.end());
        }
        padded.insert(padded.end(), 5, 0);
        EXPECT_TRUE(inspect_exact(codec, padded).self_configuring(codec));
    }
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

// §8 "Decoder input mode": the facts and the verdict of the DPB gate.
AccessUnitInfo h264_info(const test::H264Sps& sps) {
    const auto info = inspect_access_unit(VideoCodec::h264, test::annex_b({test::h264_sps(sps)}));
    EXPECT_FALSE(info.error) << *info.error;
    return info;
}
AccessUnitInfo h265_info(const test::H265Sps& sps) {
    const auto info = inspect_access_unit(VideoCodec::h265, test::annex_b({test::h265_sps(sps)}));
    EXPECT_FALSE(info.error) << *info.error;
    return info;
}
AccessUnitInfo inspect_nal(VideoCodec codec, const std::vector<std::uint8_t>& nal) {
    return inspect_access_unit(codec, test::annex_b({nal}));
}
// An H.264 SPS the gate accepts: no reordering stated, one reference.
constexpr auto eligible_h264 = [] { return test::H264Sps{.max_num_reorder = 0, .max_dec_frame_buffering = 1}; };
// And an H.265 one: no reordering, a picture buffer of two.
test::H265Sps eligible_h265() { return {.max_dec_pic_buffering_minus1 = {1}, .max_num_reorder = {0}}; }

TEST(BitstreamReorder, H264FieldsOfTheGate) {
    const auto main = h264_info({});
    ASSERT_TRUE(main.sequence);
    EXPECT_EQ(main.sequence->coded_width, 1280U);
    EXPECT_EQ(main.sequence->coded_height, 720U);
    EXPECT_EQ(main.sequence->colour.matrix, ColourMatrix::bt709);
    EXPECT_EQ(main.order.poc_type, std::optional<std::uint8_t>{0});
    EXPECT_EQ(main.order.max_num_reorder, std::optional<std::uint32_t>{2});
    EXPECT_EQ(main.order.max_references, std::optional<std::uint32_t>{1});
    EXPECT_EQ(main.dpb, DpbVerdict::may_reorder); // B-frames: keep the buffer

    const auto no_reorder = h264_info(eligible_h264());
    EXPECT_EQ(no_reorder.order.max_num_reorder, std::optional<std::uint32_t>{0});
    EXPECT_EQ(no_reorder.dpb, DpbVerdict::skippable);

    const auto poc2 = h264_info({.poc_type = 2, .restriction = false});
    EXPECT_EQ(poc2.order.poc_type, std::optional<std::uint8_t>{2});
    EXPECT_FALSE(poc2.order.max_num_reorder);
    EXPECT_EQ(poc2.dpb, DpbVerdict::skippable);
    EXPECT_EQ(h264_info({.poc_type = 2, .vui = false}).dpb, DpbVerdict::skippable);

    EXPECT_EQ(h264_info({.poc_type = 1, .restriction = false}).dpb, DpbVerdict::may_reorder);
    EXPECT_EQ(h264_info({.profile_idc = 100, .vui = false}).dpb, DpbVerdict::may_reorder); // nothing stated
}

// A baseline profile_idc bars B slices, not reordering: POC types 0 and 1 may
// put I and P pictures out of decode order.
TEST(BitstreamReorder, ABaselineProfileAloneProvesNothing) {
    for (const std::uint8_t constraints : {std::uint8_t{0}, std::uint8_t{0xc0}}) { // and constrained baseline
        for (const std::uint32_t poc : {0U, 1U}) {
            for (const bool vui : {false, true}) {
                const auto info = h264_info(
                    {.profile_idc = 66, .constraints = constraints, .poc_type = poc, .vui = vui, .restriction = false});
                EXPECT_EQ(info.dpb, DpbVerdict::may_reorder) << int{constraints} << ' ' << poc << ' ' << vui;
            }
        }
    }
}

// Three I pictures of a Constrained Baseline stream without a VUI, decoded in
// POC order 0, 4, 2: they are displayed 0, 2, 4, so the buffer must stay.
TEST(BitstreamReorder, AnAllIntraBaselineStreamThatReordersKeepsTheBuffer) {
    const auto sps = test::h264_sps({.profile_idc = 66, .constraints = 0xc0, .width_mbs = 1, .height_mbs = 1, .vui = false});
    const auto first = test::annex_b({sps, test::h264_pps(), test::h264_intra_picture(true, true, 0, 0, 40)});
    const auto second = test::annex_b({test::h264_intra_picture(false, true, 1, 4, 200)});
    const auto third = test::annex_b({test::h264_intra_picture(false, false, 2, 2, 120)});
    const auto entry = inspect_access_unit(VideoCodec::h264, first);
    ASSERT_TRUE(entry.self_configuring(VideoCodec::h264));
    ASSERT_TRUE(entry.random_access);
    EXPECT_EQ(entry.order.poc_type, std::optional<std::uint8_t>{0});
    EXPECT_FALSE(entry.order.max_num_reorder);
    EXPECT_EQ(entry.dpb, DpbVerdict::may_reorder);
    for (const auto* unit : {&first, &second, &third}) {
        const auto info = inspect_access_unit(VideoCodec::h264, *unit);
        EXPECT_TRUE(info.has_picture);
        EXPECT_EQ(info.framing, PictureFraming::whole);
    }
}

// DISABLE_DPB is documented for single-reference streams: decode order alone
// is not enough.
TEST(BitstreamReorder, MoreThanOneReferenceKeepsTheBuffer) {
    EXPECT_EQ(h264_info({.poc_type = 2, .max_num_ref_frames = 0, .vui = false}).dpb, DpbVerdict::skippable);
    EXPECT_EQ(h264_info({.poc_type = 2, .max_num_ref_frames = 2, .vui = false}).dpb, DpbVerdict::several_references);
    EXPECT_EQ(h264_info({.max_num_ref_frames = 4, .max_num_reorder = 0}).dpb, DpbVerdict::several_references);

    EXPECT_EQ(h265_info(eligible_h265()).dpb, DpbVerdict::skippable);
    EXPECT_EQ(h265_info({.max_dec_pic_buffering_minus1 = {2}, .max_num_reorder = {0}}).dpb,
              DpbVerdict::several_references);
    auto two_in_a_set = eligible_h265();
    two_in_a_set.max_dec_pic_buffering_minus1 = {2}; // room for both
    two_in_a_set.set_pictures = 2;
    EXPECT_EQ(h265_info(two_in_a_set).dpb, DpbVerdict::several_references);
    auto long_term = eligible_h265();
    long_term.long_term = true;
    EXPECT_EQ(h265_info(long_term).dpb, DpbVerdict::several_references);

    // The PPS's default active reference counts, of every PPS in the unit.
    const auto sps = test::h265_sps(eligible_h265());
    const auto with = [&sps](const std::vector<std::uint8_t>& pps) {
        return inspect_access_unit(VideoCodec::h265, test::annex_b({sps, pps})).dpb;
    };
    EXPECT_EQ(with(test::h265_pps()), DpbVerdict::skippable);
    EXPECT_EQ(with(test::h265_pps(1, 0)), DpbVerdict::several_references);
    EXPECT_EQ(with(test::h265_pps(0, 1)), DpbVerdict::several_references);
    EXPECT_EQ(with(test::h265_pps(15, 0)), DpbVerdict::unproven);
    EXPECT_EQ(with({0x44, 0x01}), DpbVerdict::unproven); // no PPS fields at all
}

// Any SPS the unit carries may be used later without a change of
// configuration: the weakest of their verdicts counts.
TEST(BitstreamReorder, TheWeakestParameterSetDecides) {
    const auto good = test::h264_sps(eligible_h264());
    auto cut = good;
    cut.pop_back();
    const auto both = inspect_access_unit(VideoCodec::h264, test::annex_b({cut, good}));
    ASSERT_FALSE(both.error) << *both.error; // same geometry and colour: accepted
    EXPECT_EQ(both.dpb, DpbVerdict::unproven);
    // The order fields are no part of the geometry and colour comparison.
    const auto mixed = inspect_access_unit(VideoCodec::h264, test::annex_b({test::h264_sps({}), good}));
    ASSERT_FALSE(mixed.error) << *mixed.error;
    EXPECT_EQ(mixed.dpb, DpbVerdict::may_reorder);
    EXPECT_EQ(inspect_nal(VideoCodec::h264, test::h264_pps()).dpb, DpbVerdict::unproven); // no SPS
}

TEST(BitstreamReorder, H264HrdAndTimingAreSkippedToTheRestriction) {
    for (const bool timing : {false, true}) {
        for (const bool nal : {false, true}) {
            for (const bool vcl : {false, true}) {
                SCOPED_TRACE(testing::Message() << timing << nal << vcl);
                auto sps = eligible_h264();
                sps.timing = timing;
                sps.nal_hrd = nal;
                sps.vcl_hrd = vcl;
                const auto zero = h264_info(sps);
                EXPECT_EQ(zero.order.max_num_reorder, std::optional<std::uint32_t>{0});
                EXPECT_EQ(zero.dpb, DpbVerdict::skippable);
                sps.max_num_reorder = 3;
                sps.max_dec_frame_buffering = 4;
                const auto three = h264_info(sps);
                EXPECT_EQ(three.order.max_num_reorder, std::optional<std::uint32_t>{3});
                EXPECT_EQ(three.dpb, DpbVerdict::may_reorder);
            }
        }
    }
}

// More reordering than buffering, buffering past the DPB limit, or less
// buffering than the reference frames: nothing is proven, even with POC type 2.
TEST(BitstreamReorder, H264AnInconsistentRestrictionIsUnproven) {
    struct Case {
        std::uint32_t references, reorder, buffering;
    };
    for (const auto& [references, reorder, buffering] : {Case{1, 3, 2}, Case{1, 0, 17}, Case{4, 0, 1}, Case{1, 0, 0}}) {
        for (const std::uint32_t poc : {0U, 2U}) {
            const auto info = h264_info({.poc_type = poc, .max_num_ref_frames = references, .max_num_reorder = reorder,
                                         .max_dec_frame_buffering = buffering});
            SCOPED_TRACE(testing::Message() << references << ' ' << reorder << ' ' << buffering << ' ' << poc);
            EXPECT_TRUE(info.sequence);
            EXPECT_FALSE(info.order.max_num_reorder);
            EXPECT_EQ(info.dpb, DpbVerdict::unproven);
        }
    }
}

// Out-of-range values leave geometry and colour as before and the verdict
// unproven.
TEST(BitstreamReorder, H264OutOfRangeFieldsAreUnproven) {
    const auto unproven = [](test::H264Sps sps, const char* what) {
        const auto info = h264_info(sps);
        ASSERT_TRUE(info.sequence) << what;
        EXPECT_EQ(info.sequence->coded_width, 1280U) << what;
        EXPECT_EQ(info.dpb, DpbVerdict::unproven) << what;
    };
    auto sps = eligible_h264();
    sps.profile_idc = 100;
    sps.scaling_delta = 127;
    EXPECT_EQ(h264_info(sps).dpb, DpbVerdict::skippable);
    sps.scaling_delta = 128;
    unproven(sps, "scaling delta");
    sps.scaling_delta = -129;
    unproven(sps, "negative scaling delta");
    sps = eligible_h264();
    sps.chroma_loc = 6;
    unproven(sps, "chroma location");
    sps = eligible_h264();
    sps.time_scale = 0;
    unproven(sps, "time scale");
    sps = eligible_h264();
    sps.max_mv_length = 17;
    unproven(sps, "motion vector length");
    sps = eligible_h264();
    sps.max_num_ref_frames = 17;
    sps.restriction = false;
    sps.poc_type = 2;
    unproven(sps, "reference frames");
    sps = eligible_h264();
    sps.log2_max_frame_num_minus4 = 13;
    unproven(sps, "frame number length");
    sps = eligible_h264();
    sps.nal_hrd = true;
    sps.cpb_cnt_minus1 = 40; // past its limit of 31: the restriction behind it is not read
    unproven(sps, "cpb count");
    EXPECT_FALSE(h264_info(sps).order.max_num_reorder);
}

// The RBSP must end exactly after its syntax, with sound emulation prevention.
TEST(BitstreamReorder, DamagedEndsAndEscapesAreUnproven) {
    for (const bool h264 : {true, false}) {
        const VideoCodec codec = h264 ? VideoCodec::h264 : VideoCodec::h265;
        const auto good = h264 ? test::h264_sps(eligible_h264()) : test::h265_sps(eligible_h265());
        SCOPED_TRACE(h264);
        ASSERT_EQ(inspect_nal(codec, good).dpb, DpbVerdict::skippable);
        auto longer = good;
        longer.push_back(0x80); // a byte behind the trailing bits
        EXPECT_EQ(inspect_nal(codec, longer).dpb, DpbVerdict::unproven);
        auto no_stop = good;
        no_stop.back() = static_cast<std::uint8_t>(no_stop.back() & (no_stop.back() - 1U)); // the stop bit cleared
        EXPECT_EQ(inspect_nal(codec, no_stop).dpb, DpbVerdict::unproven);
        auto padded = good;
        padded.back() = static_cast<std::uint8_t>(padded.back() | 1U); // a one among the alignment zeros
        if (padded.back() != good.back()) {
            EXPECT_EQ(inspect_nal(codec, padded).dpb, DpbVerdict::unproven);
        }
    }
    // An emulation prevention byte followed by more than 03, and an unescaped
    // 00 00 02, in the timing fields.
    const auto good = test::h264_sps(eligible_h264());
    const std::vector<std::uint8_t> escape{0, 0, 3};
    const auto at = std::search(good.begin(), good.end(), escape.begin(), escape.end());
    ASSERT_NE(at, good.end());
    const auto offset = static_cast<std::size_t>(at - good.begin());
    ASSERT_LE(good[offset + 3], 3U);
    auto bad_follower = good;
    bad_follower[offset + 3] = 4;
    const auto follower = inspect_access_unit(VideoCodec::h264, test::annex_b({bad_follower}));
    EXPECT_EQ(follower.dpb, DpbVerdict::unproven);
    auto unescaped = good;
    unescaped[offset + 2] = 2;
    EXPECT_EQ(inspect_access_unit(VideoCodec::h264, test::annex_b({unescaped})).dpb, DpbVerdict::unproven);
}

// A cut SPS never proves anything: either it is refused, or its geometry reads
// as before and the verdict is unproven. That includes POC type 2, whose proof
// does not come from the VUI, and the cut of the last byte alone.
TEST(BitstreamReorder, ATruncatedH264SpsNeverDisablesTheBuffer) {
    for (const std::uint32_t poc : {0U, 2U}) {
        auto sps = eligible_h264();
        sps.poc_type = poc;
        const auto nal = test::h264_sps(sps);
        ASSERT_EQ(h264_info(sps).dpb, DpbVerdict::skippable);
        unsigned accepted = 0;
        for (std::size_t length = 1; length < nal.size(); ++length) {
            const std::vector<std::uint8_t> cut(nal.begin(), nal.begin() + static_cast<std::ptrdiff_t>(length));
            const auto info = inspect_nal(VideoCodec::h264, cut);
            SCOPED_TRACE(testing::Message() << poc << ' ' << length);
            EXPECT_EQ(info.dpb, DpbVerdict::unproven);
            if (info.sequence) {
                ++accepted;
            } else {
                EXPECT_TRUE(info.error);
            }
        }
        EXPECT_GT(accepted, 0U); // cuts inside the VUI tail still give the geometry
    }
}

TEST(BitstreamReorder, H265EverySignalledSubLayerDecides) {
    const auto two = h265_info({});
    ASSERT_TRUE(two.sequence);
    EXPECT_EQ(two.sequence->coded_width, 1280U);
    EXPECT_FALSE(two.order.poc_type);
    EXPECT_EQ(two.order.max_num_reorder, std::optional<std::uint32_t>{2});
    EXPECT_EQ(two.order.max_references, std::optional<std::uint32_t>{4});
    EXPECT_EQ(two.dpb, DpbVerdict::may_reorder);

    const auto zero = h265_info(eligible_h265());
    EXPECT_EQ(zero.order.max_num_reorder, std::optional<std::uint32_t>{0});
    EXPECT_EQ(zero.dpb, DpbVerdict::skippable);

    // A lower sub-layer that reorders, or shrinks towards the highest.
    const auto lower = h265_info({.sub_layers_minus1 = 1, .max_dec_pic_buffering_minus1 = {1, 1}, .max_num_reorder = {1, 0}});
    EXPECT_EQ(lower.order.max_num_reorder, std::optional<std::uint32_t>{0}); // the highest one's, as logged
    EXPECT_NE(lower.dpb, DpbVerdict::skippable);
    const auto higher = h265_info({.sub_layers_minus1 = 2, .max_dec_pic_buffering_minus1 = {1, 1, 1}, .max_num_reorder = {0, 0, 1}});
    EXPECT_EQ(higher.dpb, DpbVerdict::may_reorder);
    EXPECT_EQ(h265_info({.sub_layers_minus1 = 1, .max_dec_pic_buffering_minus1 = {2, 1}, .max_num_reorder = {0}}).dpb,
              DpbVerdict::unproven); // the buffer shrinks
    EXPECT_EQ(h265_info({.sub_layers_minus1 = 2, .max_dec_pic_buffering_minus1 = {1}, .max_num_reorder = {0}}).dpb,
              DpbVerdict::skippable);
    // Only the highest sub-layer listed.
    const auto highest = h265_info(
        {.sub_layers_minus1 = 2, .ordering_all = false, .max_dec_pic_buffering_minus1 = {1}, .max_num_reorder = {0}});
    EXPECT_EQ(highest.order.max_num_reorder, std::optional<std::uint32_t>{0});
    EXPECT_EQ(highest.dpb, DpbVerdict::skippable);
}

TEST(BitstreamReorder, H265OutOfRangeFieldsAreUnproven) {
    for (const auto& [buffering, reorder] : {std::pair{1U, 2U}, std::pair{16U, 0U}}) {
        const auto info = h265_info({.max_dec_pic_buffering_minus1 = {buffering}, .max_num_reorder = {reorder}});
        EXPECT_FALSE(info.order.max_num_reorder);
        EXPECT_EQ(info.dpb, DpbVerdict::unproven);
    }
    auto sps = eligible_h265();
    sps.scaling_matrix_id_delta = 1; // within range from matrix 1 on
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::skippable);
    sps.scaling_matrix_id_delta = 2; // matrix 1 would predict from before matrix 0
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven);
    sps = eligible_h265();
    sps.min_spatial_segmentation = 4096;
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven);
}

TEST(BitstreamReorder, H265VuiAndExtensionFlagAreReadToTheEnd) {
    for (const bool vui : {false, true}) {
        for (const bool hrd : {false, true}) {
            for (const bool restriction : {false, true}) {
                auto sps = eligible_h265();
                sps.sub_layers_minus1 = 1;
                sps.vui = vui;
                sps.hrd = hrd;
                sps.restriction = restriction;
                SCOPED_TRACE(testing::Message() << vui << hrd << restriction);
                EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::skippable);
                sps.extension = true; // no extension is followed
                EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven);
            }
        }
    }
    auto sps = eligible_h265();
    sps.hrd = true;
    sps.cpb_cnt_minus1 = 32;
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven);
}

// An SPS that stops behind the colour fields, without the rest of its VUI and
// the extension flag, still gives the geometry and colour but proves nothing.
// Every shorter cut is refused or unproven too.
TEST(BitstreamReorder, ATruncatedH265SpsNeverDisablesTheBuffer) {
    for (const bool hrd : {false, true}) {
        auto sps = eligible_h265();
        sps.hrd = hrd;
        const auto nal = test::h265_sps(sps);
        unsigned accepted = 0;
        for (std::size_t length = 2; length < nal.size(); ++length) {
            const std::vector<std::uint8_t> cut(nal.begin(), nal.begin() + static_cast<std::ptrdiff_t>(length));
            const auto info = inspect_nal(VideoCodec::h265, cut);
            SCOPED_TRACE(testing::Message() << hrd << ' ' << length);
            EXPECT_EQ(info.dpb, DpbVerdict::unproven);
            if (info.sequence) {
                ++accepted;
                EXPECT_EQ(info.sequence->colour.matrix, ColourMatrix::bt709);
            } else {
                EXPECT_TRUE(info.error);
            }
        }
        EXPECT_GT(accepted, 0U);
    }
}

// The built-in known IDRs and the committed fixtures: whole pictures, and the
// verdicts of real encoders' SPS. x265 zerolatency states a picture buffer of
// three, so it is not a single-reference stream by the rule.
TEST(BitstreamReorder, TheKnownIdrsAreWholeAndInDecodeOrder) {
    for (const KnownIdr& idr : known_idrs()) {
        const auto info = inspect_access_unit(idr.codec, idr.access_unit);
        ASSERT_TRUE(info.sequence);
        SCOPED_TRACE(testing::Message() << static_cast<int>(idr.codec) << ' ' << idr.width);
        EXPECT_EQ(info.framing, PictureFraming::whole);
        EXPECT_EQ(info.dpb, idr.codec == VideoCodec::h264 ? DpbVerdict::skippable : DpbVerdict::several_references);
    }
}

// §8 "Decoder input mode": one decoder buffer is one whole picture.
TEST(BitstreamFraming, SplitAndDoubledPicturesAreNamed) {
    for (const bool h264 : {true, false}) {
        const VideoCodec codec = h264 ? VideoCodec::h264 : VideoCodec::h265;
        SCOPED_TRACE(h264);
        // A first slice, a later one (H.264 first_mb_in_slice 1, H.265
        // first_slice_segment_in_pic_flag 0), a delimiter and an SEI.
        const std::vector<std::uint8_t> first = h264 ? std::vector<std::uint8_t>{0x41, 0x9a, 0x21}
                                                     : std::vector<std::uint8_t>{0x02, 0x01, 0xd0, 0x21};
        const std::vector<std::uint8_t> later = h264 ? std::vector<std::uint8_t>{0x41, 0x46, 0x84}
                                                     : std::vector<std::uint8_t>{0x02, 0x01, 0x30, 0x21};
        const std::vector<std::uint8_t> aud = h264 ? std::vector<std::uint8_t>{0x09, 0xf0}
                                                   : std::vector<std::uint8_t>{0x46, 0x01, 0x50};
        const std::vector<std::uint8_t> sei = h264 ? std::vector<std::uint8_t>{0x06, 0x05, 0x01, 0x80}
                                                   : std::vector<std::uint8_t>{0x4e, 0x01, 0x05, 0x80};
        const auto framing = [codec](const std::vector<std::uint8_t>& unit) {
            return inspect_access_unit(codec, unit).framing;
        };
        using test::annex_b;
        EXPECT_EQ(framing(annex_b({first})), PictureFraming::whole);
        EXPECT_EQ(framing(annex_b({aud, sei, first, later, later})), PictureFraming::whole); // slices of one picture
        EXPECT_EQ(framing(annex_b({first, sei, aud})), PictureFraming::whole); // a delimiter behind it
        EXPECT_EQ(framing(annex_b({aud})), PictureFraming::whole);
        EXPECT_EQ(framing(annex_b({sei})), PictureFraming::whole);
        EXPECT_EQ(framing({}), PictureFraming::whole);
        auto padded = annex_b({first});
        padded.insert(padded.begin(), 3, 0); // leading_zero_8bits
        EXPECT_EQ(framing(padded), PictureFraming::whole);
        // The rest of a picture, of a NAL, and of a start code.
        EXPECT_EQ(framing(annex_b({later})), PictureFraming::continuation);
        EXPECT_EQ(framing(annex_b({later, later})), PictureFraming::continuation);
        EXPECT_EQ(framing({0x21, 0x40, 0x7f}), PictureFraming::continuation);
        EXPECT_EQ(framing({0x01, 0x41, 0x9a}), PictureFraming::continuation);
        auto tail = annex_b({first});
        tail.insert(tail.begin(), {0x55, 0x66});
        EXPECT_EQ(framing(tail), PictureFraming::continuation);
        // A slice with no header left.
        EXPECT_EQ(framing(annex_b({h264 ? std::vector<std::uint8_t>{0x41} : std::vector<std::uint8_t>{0x02, 0x01}})),
                  PictureFraming::continuation);
        // Two pictures, with or without a delimiter between them.
        EXPECT_EQ(framing(annex_b({first, first})), PictureFraming::several_pictures);
        EXPECT_EQ(framing(annex_b({first, later, first})), PictureFraming::several_pictures);
        EXPECT_EQ(framing(annex_b({first, aud, first})), PictureFraming::several_pictures);
        EXPECT_EQ(framing(annex_b({first, aud, later})), PictureFraming::several_pictures);
    }
}

// §8 "Decoder input mode": a malformed SPS never proves a single reference.
// H.265 §7.4.8: a reference picture set cannot name more pictures than the
// buffer (sps_max_dec_pic_buffering_minus1 of the highest sub-layer) holds
// beside the current picture.
TEST(BitstreamReorder, H265ASetLongerThanTheBufferIsUnproven) {
    // A buffer of one picture and a set with one reference.
    auto sps = eligible_h265();
    sps.max_dec_pic_buffering_minus1 = {0};
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven);
    sps.set_pictures = 0; // intra only: nothing to hold
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::skippable);
    // The same with the cut at a higher sub-layer, which is the one that counts.
    sps = {.sub_layers_minus1 = 1, .max_dec_pic_buffering_minus1 = {1, 0}, .max_num_reorder = {0, 0}};
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven);
    // Two negative and one positive picture in an explicit set, in a buffer of two.
    sps = eligible_h265();
    sps.max_dec_pic_buffering_minus1 = {2};
    sps.ref_sets = {{.negative = {-1, -2}, .positive = {1}}};
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven);
    // A set predicted from an earlier one counts what it derives.
    sps = eligible_h265();
    sps.ref_sets = {{.negative = {-1}}, {.inter = true, .delta_rps = -1, .flags = {{true, true}, {true, true}}}};
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven); // {-2, -1}
}

// H.265 §7.4.3.2.1: sps_temporal_id_nesting_flag is 1 with one sub-layer.
TEST(BitstreamReorder, H265TemporalIdNestingIsRequiredWithOneSubLayer) {
    auto sps = eligible_h265();
    sps.temporal_id_nesting = false;
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::unproven);
    sps.sub_layers_minus1 = 1;
    EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::skippable); // the flag is free with more
}

// H.264 §7.4.2.1.1: reserved_zero_2bits behind the constraint flags are 0.
TEST(BitstreamReorder, H264ReservedConstraintBitsAreUnproven) {
    for (const std::uint8_t constraints : {std::uint8_t{0}, std::uint8_t{0xe0}, std::uint8_t{0xfc}}) {
        auto sps = eligible_h264();
        sps.constraints = constraints;
        EXPECT_EQ(h264_info(sps).dpb, DpbVerdict::skippable) << int{constraints};
    }
    for (const std::uint8_t constraints : {std::uint8_t{1}, std::uint8_t{2}, std::uint8_t{0xc3}}) {
        auto sps = eligible_h264();
        sps.constraints = constraints;
        const auto info = h264_info(sps);
        ASSERT_TRUE(info.sequence) << int{constraints}; // geometry and colour are read as before
        EXPECT_EQ(info.dpb, DpbVerdict::unproven) << int{constraints};
    }
}

// The same kind of "shall" in the rest of the SPS: reserved or unknown values,
// and values the level contradicts, leave the verdict unproven.
TEST(BitstreamReorder, H264ReservedUnknownAndInconsistentFieldsAreUnproven) {
    const auto verdict = [](test::H264Sps sps) { return h264_info(sps).dpb; };
    EXPECT_EQ(verdict(eligible_h264()), DpbVerdict::skippable);
    for (const std::uint8_t profile : {std::uint8_t{66}, std::uint8_t{77}, std::uint8_t{88}}) {
        auto sps = eligible_h264();
        sps.profile_idc = profile;
        EXPECT_EQ(verdict(sps), DpbVerdict::skippable) << int{profile};
    }
    auto sps = eligible_h264();
    sps.profile_idc = 99; // not a profile
    EXPECT_EQ(verdict(sps), DpbVerdict::unproven);
    for (const std::uint8_t level : {std::uint8_t{0}, std::uint8_t{99}, std::uint8_t{10} /* 396 MBs, 3600 here */}) {
        sps = eligible_h264();
        sps.level_idc = level;
        EXPECT_EQ(verdict(sps), DpbVerdict::unproven) << int{level};
    }
    sps = eligible_h264();
    sps.max_dec_frame_buffering = 6; // level 3.1 at 720p holds five frames
    EXPECT_EQ(verdict(sps), DpbVerdict::unproven);
    sps.max_dec_frame_buffering = 5;
    EXPECT_NE(verdict(sps), DpbVerdict::unproven);
    sps = eligible_h264();
    sps.aspect_ratio_idc = 17; // reserved
    EXPECT_EQ(verdict(sps), DpbVerdict::unproven);
    for (const std::uint32_t idc : {1U, 16U, 255U}) {
        sps.aspect_ratio_idc = idc;
        EXPECT_EQ(verdict(sps), DpbVerdict::skippable) << idc;
    }
    sps = eligible_h264();
    sps.video_format = 6; // reserved
    EXPECT_EQ(verdict(sps), DpbVerdict::unproven);
}

// Level 1b is level_idc 9, or level_idc 11 with constraint_set3_flag in the
// Baseline, Main and Extended profiles: MaxDpbMbs 396, not level 1.1's 900. At
// 176x144 (99 macroblocks) that is four frames, not nine.
TEST(BitstreamReorder, H264Level1bHoldsFourFramesAt176x144) {
    const auto verdict = [](std::uint8_t profile, std::uint8_t constraints, std::uint8_t level, std::uint32_t refs) {
        return h264_info({.profile_idc = profile,
                          .constraints = constraints,
                          .level_idc = level,
                          .poc_type = 2,
                          .max_num_ref_frames = refs,
                          .width_mbs = 11,
                          .height_mbs = 9,
                          .vui = false})
            .dpb;
    };
    for (const std::uint8_t profile : {std::uint8_t{66}, std::uint8_t{77}, std::uint8_t{88}}) {
        SCOPED_TRACE(int{profile});
        EXPECT_EQ(verdict(profile, 0x10, 11, 5), DpbVerdict::unproven); // 1b: five frames are too many
        EXPECT_EQ(verdict(profile, 0x10, 11, 4), DpbVerdict::several_references);
        EXPECT_EQ(verdict(profile, 0x00, 11, 5), DpbVerdict::several_references); // level 1.1
    }
    EXPECT_EQ(verdict(66, 0, 9, 5), DpbVerdict::unproven);
    EXPECT_EQ(verdict(66, 0, 9, 4), DpbVerdict::several_references);
    EXPECT_EQ(verdict(66, 0xd0, 11, 5), DpbVerdict::unproven); // constrained baseline, set 3
    // constraint_set3_flag in another profile is not level 1b.
    EXPECT_EQ(verdict(100, 0x10, 11, 5), DpbVerdict::several_references);
}

TEST(BitstreamReorder, H265ReservedUnknownAndInconsistentFieldsAreUnproven) {
    const auto verdict = [](const test::H265Sps& sps) { return h265_info(sps).dpb; };
    EXPECT_EQ(verdict(eligible_h265()), DpbVerdict::skippable);
    auto sps = eligible_h265();
    sps.profile_space = 1;
    EXPECT_EQ(verdict(sps), DpbVerdict::unproven);
    for (const std::uint32_t profile : {0U, 12U}) {
        sps = eligible_h265();
        sps.profile_idc = profile;
        EXPECT_EQ(verdict(sps), DpbVerdict::unproven) << profile;
    }
    sps = eligible_h265();
    sps.reserved_bit = true; // reserved in Main, a constraint flag from profile 4 on
    EXPECT_EQ(verdict(sps), DpbVerdict::unproven);
    sps.profile_idc = 4;
    EXPECT_EQ(verdict(sps), DpbVerdict::skippable);
    sps = eligible_h265();
    sps.sub_layers_minus1 = 1;
    sps.sub_layer_reserved = 1; // reserved_zero_2bits
    EXPECT_EQ(verdict(sps), DpbVerdict::unproven);
    for (const std::uint32_t level : {0U, 94U, 30U /* 1.0: 36864 samples, 921600 here */}) {
        sps = eligible_h265();
        sps.level_idc = level;
        EXPECT_EQ(verdict(sps), DpbVerdict::unproven) << level;
    }
    // Level 3.1 at 1280x720 allows six pictures in the buffer.
    sps = {.max_dec_pic_buffering_minus1 = {5}, .max_num_reorder = {0}};
    EXPECT_NE(verdict(sps), DpbVerdict::unproven);
    sps.max_dec_pic_buffering_minus1 = {6};
    EXPECT_EQ(verdict(sps), DpbVerdict::unproven);
}

// profile_tier_level() has 44 bits behind the source flags whatever they hold:
// profiles from 4 on (RExt, which x265's Main Intra is) put constraint flags
// there, and the level that follows is read from a fixed place.
TEST(BitstreamReorder, H265ProfileTierLevelAlwaysReadsAllItsReservedBits) {
    // max_12bit, max_10bit, max_8bit, max_420chroma, intra and lower_bit_rate.
    auto sps = eligible_h265();
    sps.profile_idc = 4;
    sps.reserved_high = 0xea800000U;
    const auto info = h265_info(sps);
    ASSERT_TRUE(info.sequence);
    EXPECT_EQ(info.sequence->visible, (Rect{0, 0, 1280, 720}));
    EXPECT_EQ(info.sequence->bit_depth, 8);
    EXPECT_EQ(info.dpb, DpbVerdict::skippable);
    // Reserved in Main: the verdict goes, the rest is still read where it is.
    sps.profile_idc = 1;
    const auto main = h265_info(sps);
    ASSERT_TRUE(main.sequence);
    EXPECT_EQ(main.sequence->visible, (Rect{0, 0, 1280, 720}));
    EXPECT_EQ(main.dpb, DpbVerdict::unproven);
}

// A real SPS: `ffmpeg -f lavfi -i color=gray:s=1280x720 -frames:v 1 -c:v libx265
// -x265-params profile=main-intra:keyint=1 -f hevc` (profile_idc 4 with the
// intra constraint flags), as it came out of the encoder.
TEST(BitstreamReorder, ARealX265MainIntraSpsParses) {
    const std::vector<std::uint8_t> nal{0x42, 0x01, 0x01, 0x04, 0x08, 0x00, 0x00, 0x03, 0x00, 0x9f,
                                        0xa8, 0x00, 0x00, 0x03, 0x00, 0x00, 0x5d, 0xa0, 0x02, 0x80,
                                        0x80, 0x2d, 0x16, 0x5b, 0xa9, 0x24, 0xca, 0xf0, 0x16, 0x80,
                                        0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x0f, 0x04};
    const auto info = inspect_nal(VideoCodec::h265, nal);
    ASSERT_FALSE(info.error) << *info.error;
    ASSERT_TRUE(info.sequence);
    EXPECT_EQ(info.sequence->profile_idc, 4);
    EXPECT_EQ(info.sequence->visible, (Rect{0, 0, 1280, 720}));
    EXPECT_EQ(info.sequence->bit_depth, 8);
}

// Every committed fixture is read to its picture size, by profile or not.
TEST(Bitstream, TheCommittedFixturesParse) {
    struct Fixture {
        const char* file;
        VideoCodec codec;
        std::uint32_t width;
        std::uint32_t height;
    };
    for (const Fixture& fixture : {Fixture{"h265_480p30_gray_1f.hevc", VideoCodec::h265, 800, 480},
                                   Fixture{"h265_1440p60_gray_1f.hevc", VideoCodec::h265, 2560, 1440},
                                   Fixture{"h264_480p30_full_left_1f.h264", VideoCodec::h264, 800, 480},
                                   Fixture{"h264_1080p60_gray_1f.h264", VideoCodec::h264, 1920, 1080},
                                   Fixture{"h264_720p30_baseline_90f.h264", VideoCodec::h264, 1280, 720}}) {
        SCOPED_TRACE(fixture.file);
        std::ifstream file{std::string{AA_GPU_TEST_MEDIA_DIR} + "/" + fixture.file, std::ios::binary};
        ASSERT_TRUE(file.is_open());
        const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
        const auto info = inspect_access_unit(fixture.codec, bytes);
        ASSERT_FALSE(info.error) << *info.error;
        ASSERT_TRUE(info.sequence);
        EXPECT_EQ(info.sequence->visible, (Rect{0, 0, fixture.width, fixture.height}));
    }
}

// H.265 equations 7-61 and 7-62: an entry of the reference set whose shifted POC
// is 0 is in neither list, so it does not count towards the size of the next
// set. Sets {-1}, {+1} (from {-1} by +1: the shifted -1 is 0), {-1} (from {+1}
// by -2): reading the third set's flags with the inflated count of the second
// would take a bit that belongs to the fields behind.
TEST(BitstreamReorder, H265AShiftedPocOfZeroIsNotCounted) {
    for (const bool vui : {false, true}) {
        SCOPED_TRACE(vui);
        auto sps = eligible_h265();
        sps.vui = vui;
        sps.ref_sets = {{.negative = {-1}},
                        {.inter = true, .delta_rps = 1, .flags = {{true, true}, {true, true}}},
                        {.inter = true, .delta_rps = -2, .flags = {{true, true}, {false, false}}}};
        const auto info = h265_info(sps);
        EXPECT_EQ(info.dpb, DpbVerdict::skippable);
        EXPECT_EQ(info.order.max_references, std::optional<std::uint32_t>{1});
        // The same with an explicit second set: the same bits behind it.
        sps.ref_sets[1] = {.positive = {1}};
        EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::skippable);
        // A zero entry that is not used is no different.
        sps.ref_sets[1] = {.inter = true, .delta_rps = 1, .flags = {{false, false}, {true, true}}};
        EXPECT_EQ(h265_info(sps).dpb, DpbVerdict::skippable);
    }
}

// H.264 §7.4.1.2.4: where a picture starts is a change of frame_num, PPS,
// reference-ness, picture order count, IDR-ness or idr_pic_id, not
// first_mb_in_slice 0, which Baseline arbitrary slice order does not keep.
struct Slices {
    std::vector<std::uint8_t> sps = test::h264_sps({.vui = false});
    std::vector<std::uint8_t> pps = test::h264_pps();
    SliceContext context{};

    // Inspects one unit of the slices (and the parameter sets, when asked), in
    // the context of the units before.
    PictureFraming framing(std::initializer_list<std::vector<std::uint8_t>> nals, bool sets = false) {
        std::vector<std::uint8_t> unit;
        if (sets) {
            unit = test::annex_b({sps, pps});
        }
        const auto slices = test::annex_b(nals);
        unit.insert(unit.end(), slices.begin(), slices.end());
        const auto info = inspect_access_unit(VideoCodec::h264, unit, &context);
        EXPECT_FALSE(info.error) << *info.error;
        return info.framing;
    }
    static std::vector<std::uint8_t> p(std::uint32_t first_mb, std::uint32_t frame_num = 1, std::uint32_t poc = 2,
                                       bool reference = true) {
        return test::h264_slice({.first_mb = first_mb, .reference = reference, .frame_num = frame_num, .poc_lsb = poc});
    }
};

TEST(BitstreamFraming, H264BaselineArbitrarySliceOrderIsOnePicture) {
    for (const bool sets : {true, false}) {
        SCOPED_TRACE(sets);
        Slices slices;
        // The first unit defines the parameter sets: a later one needs none.
        ASSERT_EQ(slices.framing({test::h264_slice({.idr = true, .frame_num = 0, .poc_lsb = 0})}, true),
                  PictureFraming::whole);
        EXPECT_EQ(slices.framing({Slices::p(0)}, sets), PictureFraming::whole);
        EXPECT_EQ(slices.framing({Slices::p(0), Slices::p(40)}, sets), PictureFraming::whole);
        // A complete picture sent as slices 40, then 0.
        EXPECT_EQ(slices.framing({Slices::p(40), Slices::p(0)}, sets), PictureFraming::whole);
        // Reversed, and in a shuffled order of three.
        EXPECT_EQ(slices.framing({Slices::p(1), Slices::p(0)}, sets), PictureFraming::whole);
        EXPECT_EQ(slices.framing({Slices::p(20), Slices::p(0), Slices::p(10)}, sets), PictureFraming::whole);
        // An IDR in arbitrary order.
        const auto idr = [](std::uint32_t first_mb) {
            return test::h264_slice({.first_mb = first_mb, .idr = true, .frame_num = 0, .poc_lsb = 0});
        };
        EXPECT_EQ(slices.framing({idr(40), idr(0)}, sets), PictureFraming::whole);
    }
    // Without any parameter set ever seen the slice headers cannot be followed:
    // macroblock 0 alone decides, and still allows the order 40, 0.
    const std::vector<std::uint8_t> first{0x41, 0x9a, 0x21};
    const std::vector<std::uint8_t> later{0x41, 0x46, 0x84};
    SliceContext none;
    const auto blind = [&none](std::initializer_list<std::vector<std::uint8_t>> nals) {
        return inspect_access_unit(VideoCodec::h264, test::annex_b(nals), &none).framing;
    };
    EXPECT_EQ(blind({later, first}), PictureFraming::whole);
    EXPECT_EQ(blind({first, later}), PictureFraming::whole);
    EXPECT_EQ(blind({later}), PictureFraming::continuation);
    EXPECT_EQ(blind({first, first}), PictureFraming::several_pictures);
}

TEST(BitstreamFraming, H264EachFieldOfTheFirstSliceRuleStartsAPicture) {
    Slices slices;
    ASSERT_EQ(slices.framing({test::h264_slice({.idr = true, .frame_num = 0, .poc_lsb = 0})}, true),
              PictureFraming::whole);
    const auto two = [&slices](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        return slices.framing({a, b});
    };
    // Two pictures, each starting at macroblock 0, and in any slice order.
    EXPECT_EQ(two(Slices::p(0, 1), Slices::p(0, 2)), PictureFraming::several_pictures);
    EXPECT_EQ(two(Slices::p(0, 1), Slices::p(5, 2)), PictureFraming::several_pictures); // the second has no start
    EXPECT_EQ(two(Slices::p(0, 1, 2), Slices::p(7, 1, 4)), PictureFraming::several_pictures);          // POC only
    EXPECT_EQ(two(Slices::p(0, 1, 2, true), Slices::p(7, 1, 2, false)), PictureFraming::several_pictures); // reference-ness
    const auto idr = test::h264_slice({.first_mb = 0, .idr = true, .frame_num = 0, .poc_lsb = 0});
    EXPECT_EQ(two(Slices::p(0), idr), PictureFraming::several_pictures);
    EXPECT_EQ(two(idr, test::h264_slice({.first_mb = 3, .idr = true, .frame_num = 0, .idr_pic_id = 1, .poc_lsb = 0})),
              PictureFraming::several_pictures); // idr_pic_id
    EXPECT_EQ(two(Slices::p(0), test::h264_slice({.first_mb = 3, .frame_num = 1, .poc_lsb = 2, .pps_id = 1})),
              PictureFraming::several_pictures); // PPS
    // The same picture twice over, a copy of its macroblock 0 slice.
    EXPECT_EQ(two(Slices::p(0), Slices::p(0)), PictureFraming::several_pictures);
    // The first part of a unit that holds only a picture's tail, then a new picture.
    EXPECT_NE(two(Slices::p(40, 1), Slices::p(0, 2)), PictureFraming::whole);
    // A delimiter between two slices still ends a picture.
    EXPECT_EQ(slices.framing({Slices::p(0), std::vector<std::uint8_t>{0x09, 0xf0}, Slices::p(1)}),
              PictureFraming::several_pictures);
    // The tail of a picture (no slice at macroblock 0), alone or with more.
    EXPECT_EQ(slices.framing({Slices::p(40)}), PictureFraming::continuation);
    EXPECT_EQ(slices.framing({Slices::p(40), Slices::p(41)}), PictureFraming::continuation);
}

// With redundant_pic_cnt_present_flag a second slice at macroblock 0 may be a
// redundant copy of the picture's first, and says nothing.
TEST(BitstreamFraming, H264RedundantSlicesAreNoNewPicture) {
    Slices slices;
    slices.pps = test::h264_pps(true);
    ASSERT_EQ(slices.framing({test::h264_slice({.idr = true, .frame_num = 0, .poc_lsb = 0})}, true),
              PictureFraming::whole);
    EXPECT_EQ(slices.framing({Slices::p(0), Slices::p(0)}), PictureFraming::whole);
    EXPECT_EQ(slices.framing({Slices::p(0, 1), Slices::p(0, 2)}), PictureFraming::several_pictures); // frame_num differs
}

// A redundant slice (redundant_pic_cnt above 0) may use another PPS and repeat
// macroblocks of the picture; §7.4.1.2.4 compares primary slices only.
TEST(BitstreamFraming, H264ARedundantSliceOnAnotherPpsBelongsToThePicture) {
    SliceContext context;
    const auto inspect = [&context](std::initializer_list<std::vector<std::uint8_t>> nals) {
        const auto info = inspect_access_unit(VideoCodec::h264, test::annex_b(nals), &context);
        EXPECT_FALSE(info.error) << *info.error;
        return info.framing;
    };
    ASSERT_EQ(inspect({test::h264_sps({.vui = false}), test::h264_pps(true, 0), test::h264_pps(true, 1),
                       test::h264_slice({.idr = true, .frame_num = 0, .poc_lsb = 0, .redundant_pic_cnt = 0})}),
              PictureFraming::whole);
    const auto slice = [](std::uint32_t first_mb, std::uint32_t pps_id, std::uint32_t count) {
        return test::h264_slice({.first_mb = first_mb, .frame_num = 1, .poc_lsb = 2, .pps_id = pps_id,
                                 .redundant_pic_cnt = count});
    };
    // A primary slice at macroblock 0 on PPS 0, a redundant one at 40 on PPS 1.
    EXPECT_EQ(inspect({slice(0, 0, 0), slice(40, 1, 1)}), PictureFraming::whole);
    EXPECT_EQ(inspect({slice(0, 0, 0), slice(40, 1, 1), slice(20, 0, 0)}), PictureFraming::whole);
    // A redundant copy of macroblock 0 is still no new picture.
    EXPECT_EQ(inspect({slice(0, 0, 0), slice(0, 1, 1)}), PictureFraming::whole);
    // Two primary slices on different PPS are two pictures.
    EXPECT_EQ(inspect({slice(0, 0, 0), slice(40, 1, 0)}), PictureFraming::several_pictures);
}

// A slice header cut off inside redundant_pic_cnt has still shown its frame_num:
// a new frame_num behind a whole picture is a second picture, not a redundant
// copy of the first.
TEST(BitstreamFraming, H264AHeaderCutInsideTheRedundantCountStillShowsTheBoundary) {
    SliceContext context;
    const auto inspect = [&context](std::initializer_list<std::vector<std::uint8_t>> nals) {
        return inspect_access_unit(VideoCodec::h264, test::annex_b(nals), &context).framing;
    };
    ASSERT_EQ(inspect({test::h264_sps({.vui = false}), test::h264_pps(true, 0),
                       test::h264_slice({.idr = true, .frame_num = 0, .poc_lsb = 0, .redundant_pic_cnt = 0})}),
              PictureFraming::whole);
    // first_mb 0 (1 bit), slice_type P (5), pps_id 0 (1), frame_num (4) and
    // poc_lsb (6) are 17 bits; the count 1000 starts with nine zero bits, so a
    // cut after three payload bytes ends inside them. An odd poc_lsb keeps the
    // last byte nonzero, so it is no trailing_zero_8bits.
    auto cut = test::h264_slice({.first_mb = 0, .frame_num = 2, .poc_lsb = 5, .redundant_pic_cnt = 1000});
    cut.resize(1 + 3);
    EXPECT_EQ(inspect({test::h264_slice({.frame_num = 1, .poc_lsb = 2, .redundant_pic_cnt = 0}), cut}),
              PictureFraming::several_pictures);
}

// A PPS with slice groups (FMO, here map type 0 of two groups) still states
// redundant_pic_cnt_present_flag behind them: a redundant slice on another such
// PPS belongs to the primary picture.
TEST(BitstreamFraming, H264ARedundantSliceUnderSliceGroupsBelongsToThePicture) {
    const auto fmo_pps = [](std::uint32_t id) {
        test::BitWriter w;
        w.ue(id);      // pic_parameter_set_id
        w.ue(0);       // seq_parameter_set_id
        w.flag(false); // entropy_coding_mode_flag
        w.flag(false); // bottom_field_pic_order_in_frame_present_flag
        w.ue(1);       // num_slice_groups_minus1: two groups
        w.ue(0);       // slice_group_map_type: interleaved
        w.ue(39);      // run_length_minus1, group 0
        w.ue(39);      // run_length_minus1, group 1
        w.ue(0);       // num_ref_idx_l0_default_active_minus1
        w.ue(0);       // num_ref_idx_l1_default_active_minus1
        w.u(3, 0);     // weighted_pred_flag, weighted_bipred_idc
        w.se(0);       // pic_init_qp_minus26
        w.se(0);       // pic_init_qs_minus26
        w.se(0);       // chroma_qp_index_offset
        w.u(2, 0);     // deblocking control, constrained intra
        w.flag(true);  // redundant_pic_cnt_present_flag
        std::vector<std::uint8_t> nal{0x68};
        const auto payload = w.rbsp();
        nal.insert(nal.end(), payload.begin(), payload.end());
        return nal;
    };
    SliceContext context;
    const auto inspect = [&context](std::initializer_list<std::vector<std::uint8_t>> nals) {
        const auto info = inspect_access_unit(VideoCodec::h264, test::annex_b(nals), &context);
        EXPECT_FALSE(info.error) << *info.error;
        return info.framing;
    };
    ASSERT_EQ(inspect({test::h264_sps({.vui = false}), fmo_pps(0), fmo_pps(1),
                       test::h264_slice({.idr = true, .frame_num = 0, .poc_lsb = 0, .redundant_pic_cnt = 0})}),
              PictureFraming::whole);
    const auto slice = [](std::uint32_t first_mb, std::uint32_t pps_id, std::uint32_t count) {
        return test::h264_slice({.first_mb = first_mb, .frame_num = 1, .poc_lsb = 2, .pps_id = pps_id,
                                 .redundant_pic_cnt = count});
    };
    EXPECT_EQ(inspect({slice(0, 0, 0), slice(40, 1, 1)}), PictureFraming::whole);
    // Two primary slices on different PPS are still two pictures.
    EXPECT_EQ(inspect({slice(0, 0, 0), slice(40, 1, 0)}), PictureFraming::several_pictures);
}

// A parameter set after a picture's slices begins the next access unit.
TEST(BitstreamFraming, AParameterSetAfterThePictureIsAnotherAccessUnit) {
    SliceContext context;
    const auto sps = test::h264_sps({.vui = false});
    const auto info = inspect_access_unit(
        VideoCodec::h264,
        test::annex_b({sps, test::h264_pps(), test::h264_slice({.idr = true, .frame_num = 0, .poc_lsb = 0}), sps}),
        &context);
    EXPECT_EQ(info.framing, PictureFraming::several_pictures);
}

// #316: the PPS IDs a decoder given exactly these sets can decode, and the IDs
// the slices of a unit name.
TEST(Bitstream, UsablePpsNeedTheirSpsAndVpsAmongTheSets) {
    for (const auto codec : {VideoCodec::h264, VideoCodec::h265}) {
        SCOPED_TRACE(static_cast<int>(codec));
        const KnownIdr* idr = find_known_idr(codec, 8, 1280, 720);
        const auto info = inspect_access_unit(codec, idr->access_unit);
        ASSERT_TRUE(info.references_resolved);
        EXPECT_EQ(info.slice_pps, std::set<std::uint32_t>{0});
        auto sets = info.parameter_sets;
        EXPECT_EQ(usable_pps(codec, sets), std::set<std::uint32_t>{0});
        std::reverse(sets.begin(), sets.end()); // order does not matter
        EXPECT_EQ(usable_pps(codec, sets), std::set<std::uint32_t>{0});
        sets.erase(sets.begin() + 1); // the SPS
        EXPECT_TRUE(usable_pps(codec, sets).empty());
    }
    // An H.264 PPS on an SPS ID that was never defined.
    auto sets = inspect_access_unit(VideoCodec::h264, find_known_idr(VideoCodec::h264, 8, 1280, 720)->access_unit)
                    .parameter_sets;
    sets.push_back(test::h264_pps(false, 1, false, 1));
    sets.push_back(test::h264_pps(false, 2));
    EXPECT_EQ(usable_pps(VideoCodec::h264, sets), (std::set<std::uint32_t>{0, 2}));
}

// #316 review: a set whose NAL header a base-layer decoder skips or rejects is
// no definition, by the same rule inspection uses.
TEST(Bitstream, UsablePpsIgnoresSetsWithAForeignHeader) {
    auto h264 = inspect_access_unit(VideoCodec::h264, find_known_idr(VideoCodec::h264, 8, 1280, 720)->access_unit)
                    .parameter_sets;
    h264.back()[0] |= 0x80U; // the PPS: forbidden_zero_bit
    EXPECT_TRUE(usable_pps(VideoCodec::h264, h264).empty());
    const auto h265 =
        inspect_access_unit(VideoCodec::h265, find_known_idr(VideoCodec::h265, 8, 1280, 720)->access_unit)
            .parameter_sets;
    for (const std::size_t at : {0U, 1U, 2U}) { // the VPS, the SPS, the PPS
        SCOPED_TRACE(at);
        auto layered = h265;
        layered[at][1] = static_cast<std::uint8_t>((layered[at][1] & 0x07U) | 0x08U); // nuh_layer_id 1
        EXPECT_TRUE(usable_pps(VideoCodec::h265, layered).empty());
        auto forbidden = h265;
        forbidden[at][0] |= 0x80U;
        EXPECT_TRUE(usable_pps(VideoCodec::h265, forbidden).empty());
    }
}

} // namespace
} // namespace aa::consumer::gpu
