// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/consumer/gpu/Bitstream.hpp>
#include <aa/consumer/gpu/KnownFrame.hpp>

#include "SpsWriter.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <initializer_list>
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

// §8 "Decoder input mode": the SPS fields of the reorder gate.
std::optional<SequenceInfo> h264_sequence(const test::H264Sps& sps) {
    const auto info = inspect_access_unit(VideoCodec::h264, test::annex_b({test::h264_sps(sps)}));
    EXPECT_FALSE(info.error) << *info.error;
    return info.sequence;
}
std::optional<SequenceInfo> h265_sequence(const test::H265Sps& sps) {
    const auto info = inspect_access_unit(VideoCodec::h265, test::annex_b({test::h265_sps(sps)}));
    EXPECT_FALSE(info.error) << *info.error;
    return info.sequence;
}

TEST(BitstreamReorder, H264FieldsOfTheGate) {
    const auto main = h264_sequence({});
    ASSERT_TRUE(main);
    EXPECT_EQ(main->coded_width, 1280U);
    EXPECT_EQ(main->coded_height, 720U);
    EXPECT_EQ(main->colour.matrix, ColourMatrix::bt709);
    EXPECT_EQ(main->poc_type, std::optional<std::uint8_t>{0});
    EXPECT_EQ(main->max_num_reorder, std::optional<std::uint32_t>{2});
    EXPECT_FALSE(never_reorders(VideoCodec::h264, *main)); // B-frames: keep the reorder buffer

    const auto no_reorder = h264_sequence({.max_num_reorder = 0});
    ASSERT_TRUE(no_reorder);
    EXPECT_EQ(no_reorder->max_num_reorder, std::optional<std::uint32_t>{0});
    EXPECT_TRUE(never_reorders(VideoCodec::h264, *no_reorder));

    const auto poc2 = h264_sequence({.poc_type = 2, .restriction = false});
    ASSERT_TRUE(poc2);
    EXPECT_EQ(poc2->poc_type, std::optional<std::uint8_t>{2});
    EXPECT_FALSE(poc2->max_num_reorder);
    EXPECT_TRUE(never_reorders(VideoCodec::h264, *poc2));

    const auto poc1 = h264_sequence({.poc_type = 1, .restriction = false});
    ASSERT_TRUE(poc1);
    EXPECT_EQ(poc1->poc_type, std::optional<std::uint8_t>{1});
    EXPECT_FALSE(never_reorders(VideoCodec::h264, *poc1));

    const auto baseline = h264_sequence({.profile_idc = 66, .restriction = false});
    ASSERT_TRUE(baseline);
    EXPECT_TRUE(never_reorders(VideoCodec::h264, *baseline)); // baseline has no B slices

    const auto high = h264_sequence({.profile_idc = 100, .vui = false});
    ASSERT_TRUE(high);
    EXPECT_FALSE(high->max_num_reorder);
    EXPECT_FALSE(never_reorders(VideoCodec::h264, *high)); // nothing stated: unproven
}

TEST(BitstreamReorder, H264HrdAndTimingAreSkippedToTheRestriction) {
    for (const bool timing : {false, true}) {
        for (const bool nal : {false, true}) {
            for (const bool vcl : {false, true}) {
                SCOPED_TRACE(testing::Message() << timing << nal << vcl);
                const auto zero = h264_sequence(
                    {.timing = timing, .nal_hrd = nal, .vcl_hrd = vcl, .max_num_reorder = 0, .max_dec_frame_buffering = 1});
                ASSERT_TRUE(zero);
                EXPECT_EQ(zero->max_num_reorder, std::optional<std::uint32_t>{0});
                const auto three = h264_sequence({.timing = timing, .nal_hrd = nal, .vcl_hrd = vcl, .max_num_reorder = 3});
                ASSERT_TRUE(three);
                EXPECT_EQ(three->max_num_reorder, std::optional<std::uint32_t>{3});
            }
        }
    }
}

TEST(BitstreamReorder, H264OutOfRangeReorderIsUnproven) {
    // More reordering than buffering, and buffering past the DPB limit.
    for (const auto& [reorder, buffering] : {std::pair{3U, 2U}, std::pair{0U, 17U}}) {
        const auto sequence = h264_sequence({.max_num_reorder = reorder, .max_dec_frame_buffering = buffering});
        ASSERT_TRUE(sequence);
        EXPECT_FALSE(sequence->max_num_reorder);
        EXPECT_FALSE(never_reorders(VideoCodec::h264, *sequence));
    }
}

// A cut SPS never proves anything: either it is refused, or the restriction
// it lost reads as unknown. The SPS is otherwise accepted as before.
TEST(BitstreamReorder, ATruncatedH264SpsNeverDisablesTheReorderBuffer) {
    const auto nal = test::h264_sps({.max_num_reorder = 0, .max_dec_frame_buffering = 1});
    ASSERT_TRUE(never_reorders(VideoCodec::h264, *h264_sequence({.max_num_reorder = 0, .max_dec_frame_buffering = 1})));
    unsigned accepted = 0;
    for (std::size_t length = 1; length + 2 <= nal.size(); ++length) {
        const std::vector<std::uint8_t> cut(nal.begin(), nal.begin() + static_cast<std::ptrdiff_t>(length));
        const auto info = inspect_access_unit(VideoCodec::h264, test::annex_b({cut}));
        SCOPED_TRACE(length);
        if (info.sequence) {
            ++accepted;
            EXPECT_FALSE(info.sequence->max_num_reorder);
            EXPECT_FALSE(never_reorders(VideoCodec::h264, *info.sequence));
        } else {
            EXPECT_TRUE(info.error);
        }
    }
    EXPECT_GT(accepted, 0U); // cuts inside the VUI tail still give the geometry
}

TEST(BitstreamReorder, AMalformedH264HrdLeavesTheReorderUnproven) {
    // cpb_cnt_minus1 past its limit of 31: the restriction behind it is not read.
    const auto sequence = h264_sequence({.nal_hrd = true, .cpb_cnt_minus1 = 40, .max_num_reorder = 0});
    ASSERT_TRUE(sequence); // the geometry and colour before it still count
    EXPECT_FALSE(sequence->max_num_reorder);
    EXPECT_FALSE(never_reorders(VideoCodec::h264, *sequence));
}

TEST(BitstreamReorder, H265HighestSubLayerDecides) {
    const auto two = h265_sequence({});
    ASSERT_TRUE(two);
    EXPECT_EQ(two->coded_width, 1280U);
    EXPECT_FALSE(two->poc_type);
    EXPECT_EQ(two->max_num_reorder, std::optional<std::uint32_t>{2});
    EXPECT_FALSE(never_reorders(VideoCodec::h265, *two));

    const auto zero = h265_sequence({.max_num_reorder = {0}});
    ASSERT_TRUE(zero);
    EXPECT_EQ(zero->max_num_reorder, std::optional<std::uint32_t>{0});
    EXPECT_TRUE(never_reorders(VideoCodec::h265, *zero));

    // Three sub-layers listed: the highest one's depth counts.
    const auto layered = h265_sequence(
        {.sub_layers_minus1 = 2, .max_dec_pic_buffering_minus1 = {1, 2, 3}, .max_num_reorder = {0, 0, 1}});
    ASSERT_TRUE(layered);
    EXPECT_EQ(layered->max_num_reorder, std::optional<std::uint32_t>{1});
    EXPECT_FALSE(never_reorders(VideoCodec::h265, *layered));
    const auto layered_zero = h265_sequence({.sub_layers_minus1 = 2, .max_num_reorder = {0}});
    ASSERT_TRUE(layered_zero);
    EXPECT_TRUE(never_reorders(VideoCodec::h265, *layered_zero));
    // Only the highest sub-layer listed.
    const auto highest = h265_sequence({.sub_layers_minus1 = 2, .ordering_all = false, .max_num_reorder = {0}});
    ASSERT_TRUE(highest);
    EXPECT_EQ(highest->max_num_reorder, std::optional<std::uint32_t>{0});

    // An H.264-only proof does not carry over: profile and POC type are not read.
    SequenceInfo baseline_like = *two;
    baseline_like.profile_idc = 66;
    baseline_like.poc_type = 2;
    EXPECT_FALSE(never_reorders(VideoCodec::h265, baseline_like));
    EXPECT_FALSE(never_reorders(VideoCodec::vp9, *zero));
}

TEST(BitstreamReorder, H265OutOfRangeReorderIsUnproven) {
    for (const auto& [buffering, reorder] : {std::pair{1U, 2U}, std::pair{16U, 0U}}) {
        const auto sequence = h265_sequence({.max_dec_pic_buffering_minus1 = {buffering}, .max_num_reorder = {reorder}});
        ASSERT_TRUE(sequence);
        EXPECT_FALSE(sequence->max_num_reorder);
        EXPECT_FALSE(never_reorders(VideoCodec::h265, *sequence));
    }
}

TEST(BitstreamReorder, ATruncatedH265SpsIsRefused) {
    const auto nal = test::h265_sps({.max_num_reorder = {0}});
    for (std::size_t length = 2; length + 2 <= nal.size(); ++length) {
        const std::vector<std::uint8_t> cut(nal.begin(), nal.begin() + static_cast<std::ptrdiff_t>(length));
        const auto info = inspect_access_unit(VideoCodec::h265, test::annex_b({cut}));
        SCOPED_TRACE(length);
        EXPECT_TRUE(info.error);
        EXPECT_FALSE(info.sequence && never_reorders(VideoCodec::h265, *info.sequence));
    }
}

// The built-in known IDRs (x264/x265 zerolatency): no reordering stated.
TEST(BitstreamReorder, TheKnownIdrsNeverReorder) {
    for (const KnownIdr& idr : known_idrs()) {
        const auto info = inspect_access_unit(idr.codec, idr.access_unit);
        ASSERT_TRUE(info.sequence);
        SCOPED_TRACE(testing::Message() << static_cast<int>(idr.codec) << ' ' << idr.width);
        EXPECT_TRUE(never_reorders(idr.codec, *info.sequence));
    }
}

} // namespace
} // namespace aa::consumer::gpu
