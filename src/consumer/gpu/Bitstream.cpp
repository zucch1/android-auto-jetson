// SPDX-License-Identifier: GPL-3.0-or-later
// Annex-B inspection from the ITU-T H.264 and H.265 syntax tables: NAL types,
// the SPS fields up to the VUI colour and chroma location, picture boundaries,
// and, for the decoded picture buffer verdict, the whole SPS (H.264 VUI
// bitstream_restriction, H.265 sub-layer ordering, reference picture sets, VUI
// and extension flag) and the H.265 PPS reference counts.
#include <aa/consumer/gpu/Bitstream.hpp>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace aa::consumer::gpu {

namespace {

constexpr std::size_t kMaxSpsBytes = 64U * 1024U;
constexpr std::uint32_t kMaxDimension = 16384;

class Bits final {
public:
    explicit Bits(std::span<const std::uint8_t> ebsp) {
        rbsp_.reserve(ebsp.size());
        unsigned zeros = 0;
        bool escaped = false;
        for (const std::uint8_t byte : ebsp) {
            // Behind an emulation prevention byte only 00 to 03 may follow.
            escapes_valid_ = escapes_valid_ && !(escaped && byte > 3);
            escaped = zeros >= 2 && byte == 3;
            if (escaped) {
                zeros = 0;
                continue;
            }
            // 00 00 00, 00 00 01 and 00 00 02 never occur inside a NAL.
            escapes_valid_ = escapes_valid_ && !(zeros >= 2 && byte < 3);
            rbsp_.push_back(byte);
            zeros = byte == 0 ? zeros + 1 : 0;
        }
        // A final 03 escapes nothing (only cabac_zero_words end that way).
        escapes_valid_ = escapes_valid_ && !escaped;
    }

    std::uint32_t u(unsigned width) {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < width; ++i) {
            if (position_ >= rbsp_.size() * 8) {
                good_ = false;
                return 0;
            }
            const std::uint8_t byte = rbsp_[position_ / 8];
            value = (value << 1U) | ((byte >> (7U - position_ % 8)) & 1U);
            ++position_;
        }
        return value;
    }
    bool flag() { return u(1) != 0; }
    void skip(unsigned width) {
        while (width > 32 && good_) {
            u(32);
            width -= 32;
        }
        u(width);
    }
    std::uint32_t ue() {
        unsigned zeros = 0;
        while (good_ && !flag()) {
            if (++zeros >= 32) {
                good_ = false;
            }
        }
        if (!good_ || zeros == 0) {
            return 0;
        }
        return (1U << zeros) - 1U + u(zeros);
    }
    std::int32_t se() {
        const std::uint32_t code = ue();
        const auto half = static_cast<std::int32_t>(code / 2);
        return code % 2 != 0 ? half + 1 : -half;
    }
    [[nodiscard]] bool good() const { return good_; }
    // The syntax ends exactly here: every read stayed inside the payload, its
    // emulation prevention is sound, and only rbsp_trailing_bits are left (the
    // stop bit, then zeros to the end of that byte, which is the last one).
    [[nodiscard]] bool complete() const {
        const std::size_t size = rbsp_.size() * 8;
        if (!good_ || !escapes_valid_ || position_ >= size || size - position_ > 8) {
            return false;
        }
        const auto left = static_cast<unsigned>(size - position_);
        return (rbsp_.back() & ((1U << left) - 1U)) == 1U << (left - 1U);
    }

private:
    std::vector<std::uint8_t> rbsp_;
    std::size_t position_{};
    bool good_{true};
    bool escapes_valid_{true};
};

ColourMatrix matrix_of(std::uint32_t iso) {
    switch (iso) {
    case 1: return ColourMatrix::bt709;
    case 2: return ColourMatrix::unspecified;
    case 5: case 6: return ColourMatrix::bt601;
    case 9: case 10: return ColourMatrix::bt2020;
    default: return ColourMatrix::other;
    }
}

ColourPrimaries primaries_of(std::uint32_t iso) {
    switch (iso) {
    case 1: return ColourPrimaries::bt709;
    case 2: return ColourPrimaries::unspecified;
    case 5: case 6: return ColourPrimaries::bt601;
    case 9: return ColourPrimaries::bt2020;
    default: return ColourPrimaries::other;
    }
}

ColourTransfer transfer_of(std::uint32_t iso) {
    switch (iso) {
    case 1: case 6: case 13: case 14: case 15: return ColourTransfer::sdr;
    case 2: return ColourTransfer::unspecified;
    case 16: return ColourTransfer::pq;
    case 18: return ColourTransfer::hlg;
    default: return ColourTransfer::other;
    }
}

ChromaSiting siting_of(std::uint32_t location) {
    switch (location) {
    case 0: return ChromaSiting::left;
    case 1: return ChromaSiting::center;
    case 2: return ChromaSiting::top_left;
    default: return ChromaSiting::other;
    }
}

// Clears `sound` unless `ok`: a doubt about the SPS for the DPB verdict only.
void require(bool& sound, bool ok) { sound = sound && ok; }

// The common start of the H.264 and H.265 VUI: aspect ratio, overscan, video
// signal type and chroma location.
bool vui_colour(Bits& bits, SignalledColour& colour, bool& sound) {
    if (bits.flag()) { // aspect_ratio_info_present_flag
        const std::uint32_t idc = bits.u(8);
        require(sound, idc <= 16 || idc == 255); // 17 to 254 are reserved
        if (idc == 255) {                        // Extended_SAR
            bits.skip(32);
        }
    }
    if (bits.flag()) { // overscan_info_present_flag
        bits.skip(1);
    }
    if (bits.flag()) { // video_signal_type_present_flag
        require(sound, bits.u(3) <= 5); // video_format: 6 and 7 are reserved
        colour.range = bits.flag() ? ColourRange::full : ColourRange::limited;
        if (bits.flag()) { // colour_description_present_flag
            colour.primaries = primaries_of(bits.u(8));
            colour.transfer = transfer_of(bits.u(8));
            colour.matrix = matrix_of(bits.u(8));
        }
    }
    if (bits.flag()) { // chroma_loc_info_present_flag
        const std::uint32_t top = bits.ue();
        const std::uint32_t bottom = bits.ue();
        require(sound, top <= 5 && bottom <= 5);
        colour.siting = top == bottom ? siting_of(top) : ChromaSiting::other;
    }
    return bits.good();
}

// hrd_parameters() of the H.264 VUI (E.1.2), skipped.
bool h264_hrd(Bits& bits) {
    const std::uint32_t count = bits.ue() + 1; // cpb_cnt_minus1 + 1
    if (count > 32) {
        return false;
    }
    bits.skip(8); // bit_rate_scale, cpb_size_scale
    for (std::uint32_t i = 0; i < count && bits.good(); ++i) {
        bits.ue();    // bit_rate_value_minus1
        bits.ue();    // cpb_size_value_minus1
        bits.skip(1); // cbr_flag
    }
    bits.skip(20); // four 5-bit length and delay fields
    return bits.good();
}

// The H.264 VUI after the chroma location (E.1.1) through bitstream_restriction,
// which ends it: max_num_reorder_frames, or none when the restriction is
// absent, the VUI is cut short or the values are out of range or contradict
// each other, `references` (max_num_ref_frames) or `max_dpb_frames`, what the
// level allows.
std::optional<std::uint32_t> h264_vui_tail(Bits& bits, std::uint32_t references, std::uint32_t max_dpb_frames,
                                           bool& sound) {
    if (bits.flag()) { // timing_info_present_flag
        const std::uint32_t units = bits.u(32);
        const std::uint32_t scale = bits.u(32);
        require(sound, units != 0 && scale != 0);
        bits.skip(1); // fixed_frame_rate_flag
    }
    const bool nal_hrd = bits.flag();
    if (nal_hrd && !h264_hrd(bits)) {
        sound = false;
        return std::nullopt;
    }
    const bool vcl_hrd = bits.flag();
    if (vcl_hrd && !h264_hrd(bits)) {
        sound = false;
        return std::nullopt;
    }
    if (nal_hrd || vcl_hrd) {
        bits.skip(1); // low_delay_hrd_flag
    }
    bits.skip(1);       // pic_struct_present_flag
    if (!bits.flag()) { // bitstream_restriction_flag
        return std::nullopt;
    }
    bits.skip(1); // motion_vectors_over_pic_boundaries_flag
    for (unsigned i = 0; i < 4; ++i) {
        // max_bytes_per_pic_denom, max_bits_per_mb_denom and the two
        // log2_max_mv_length fields: none exceeds 16.
        require(sound, bits.ue() <= 16);
    }
    const std::uint32_t reorder = bits.ue();
    const std::uint32_t buffering = bits.ue(); // max_dec_frame_buffering
    if (!bits.good() || buffering > max_dpb_frames || reorder > buffering || buffering < references) {
        sound = false;
        return std::nullopt;
    }
    return reorder;
}

// What one SPS says, for each of its uses.
struct ParsedSps {
    SequenceInfo sequence{};
    SpsOrder order{};
    DpbVerdict dpb{DpbVerdict::unproven};
    std::uint32_t id{};
    std::uint32_t vps_id{}; // H.265
    SliceContext::Sps slice{}; // H.264
};

// MaxDpbMbs of an H.264 level (Table A-1); 0 for a level_idc the table lacks.
// Level 1b is level_idc 9, or level_idc 11 with constraint_set3_flag in the
// Baseline, Main and Extended profiles (A.3.1): 396, not level 1.1's 900.
std::uint32_t h264_max_dpb_mbs(std::uint32_t level_idc, bool level_1b) {
    if (level_1b) {
        return 396;
    }
    switch (level_idc) {
    case 9: case 10: return 396;
    case 11: return 900;
    case 12: case 13: case 20: return 2376;
    case 21: return 4752;
    case 22: case 30: return 8100;
    case 31: return 18000;
    case 32: return 20480;
    case 40: case 41: return 32768;
    case 42: return 34816;
    case 50: return 110400;
    case 51: case 52: return 184320;
    case 60: case 61: case 62: return 696320;
    default: return 0;
    }
}

// MaxLumaPs of an H.265 level (Table A.8); 0 for a general_level_idc it lacks.
std::uint32_t h265_max_luma_ps(std::uint32_t level_idc) {
    switch (level_idc) {
    case 30: return 36864;
    case 60: return 122880;
    case 63: return 245760;
    case 90: return 552960;
    case 93: return 983040;
    case 120: case 123: return 2228224;
    case 150: case 153: case 156: return 8912896;
    case 180: case 183: case 186: return 35651584;
    default: return 0;
    }
}

// MaxDpbSize (A-2) of an H.265 picture of `luma_samples` at a level of `max_luma_ps`.
std::uint32_t h265_max_dpb_size(std::uint32_t luma_samples, std::uint32_t max_luma_ps) {
    if (luma_samples <= max_luma_ps / 4) {
        return 16;
    }
    return luma_samples <= max_luma_ps / 2 ? 12 : luma_samples <= max_luma_ps / 4 * 3 ? 8 : 6;
}

// Crop in luma samples from the conformance window; 4:2:0 crop units are 2.
bool apply_crop(SequenceInfo& info, std::uint32_t left, std::uint32_t right, std::uint32_t top, std::uint32_t bottom,
                std::uint32_t unit_x, std::uint32_t unit_y) {
    const std::uint64_t x = std::uint64_t{unit_x} * (std::uint64_t{left} + right);
    const std::uint64_t y = std::uint64_t{unit_y} * (std::uint64_t{top} + bottom);
    if (x >= info.coded_width || y >= info.coded_height) {
        return false;
    }
    info.visible = Rect{unit_x * left, unit_y * top, static_cast<std::uint32_t>(info.coded_width - x),
                        static_cast<std::uint32_t>(info.coded_height - y)};
    return true;
}

std::optional<std::string> h264_sps(std::span<const std::uint8_t> payload, ParsedSps& sps) {
    SequenceInfo& info = sps.sequence;
    bool sound = true; // for the DPB verdict only
    Bits bits(payload);
    info.profile_idc = static_cast<std::uint8_t>(bits.u(8));
    // constraint_set0..5_flag, then reserved_zero_2bits, which shall be 0.
    const std::uint32_t constraints = bits.u(8);
    require(sound, (constraints & 3U) == 0);
    info.level_idc = static_cast<std::uint8_t>(bits.u(8));
    sps.id = bits.ue(); // seq_parameter_set_id
    require(sound, sps.id <= 31);
    switch (info.profile_idc) {
    case 66: case 77: case 88:
        break;
    case 44: case 83: case 86: case 100: case 110: case 118: case 122:
    case 128: case 134: case 135: case 138: case 139: case 144: case 244: {
        const std::uint32_t chroma = bits.ue();
        if (chroma != 1) {
            return "h264_sps:chroma_format";
        }
        const std::uint32_t luma = bits.ue();
        const std::uint32_t chroma_depth = bits.ue();
        if (luma != chroma_depth || luma > 6) {
            return "h264_sps:bit_depth";
        }
        info.bit_depth = static_cast<std::uint8_t>(8 + luma);
        bits.skip(1);      // qpprime_y_zero_transform_bypass_flag
        if (bits.flag()) { // seq_scaling_matrix_present_flag
            for (unsigned list = 0; list < 8; ++list) {
                if (!bits.flag()) {
                    continue;
                }
                std::int32_t next = 8;
                std::int32_t last = 8;
                for (unsigned i = 0; i < (list < 6 ? 16U : 64U) && next != 0 && bits.good(); ++i) {
                    const std::int32_t delta = bits.se();
                    require(sound, delta >= -128 && delta <= 127);
                    next = (last + delta % 256 + 256) % 256;
                    last = next != 0 ? next : last;
                }
            }
        }
        break;
    }
    default:
        require(sound, false); // a profile_idc this parser does not know
        break;
    }
    const std::uint32_t frame_num_minus4 = bits.ue(); // log2_max_frame_num_minus4
    require(sound, frame_num_minus4 <= 12);
    sps.slice.frame_num_bits = static_cast<std::uint8_t>(std::min(frame_num_minus4, 12U) + 4);
    const std::uint32_t order = bits.ue();
    sps.slice.poc_type = static_cast<std::uint8_t>(std::min(order, 3U));
    if (order == 0) {
        const std::uint32_t lsb_minus4 = bits.ue(); // log2_max_pic_order_cnt_lsb_minus4
        require(sound, lsb_minus4 <= 12);
        sps.slice.poc_lsb_bits = static_cast<std::uint8_t>(std::min(lsb_minus4, 12U) + 4);
    } else if (order == 1) {
        sps.slice.delta_always_zero = bits.flag(); // delta_pic_order_always_zero_flag
        bits.se();
        bits.se();
        const std::uint32_t cycle = bits.ue();
        if (cycle > 255) {
            return "h264_sps:poc_cycle";
        }
        for (std::uint32_t i = 0; i < cycle; ++i) {
            bits.se();
        }
    } else if (order != 2) {
        return "h264_sps:poc_type";
    }
    sps.order.poc_type = static_cast<std::uint8_t>(order);
    const std::uint32_t references = bits.ue(); // max_num_ref_frames
    sps.order.max_references = references;
    require(sound, references <= 16);
    bits.skip(1); // gaps_in_frame_num_value_allowed_flag
    const std::uint32_t width_mbs = bits.ue() + 1;
    const std::uint32_t height_units = bits.ue() + 1;
    const bool frame_mbs_only = bits.flag();
    if (!frame_mbs_only) {
        return "h264_sps:interlaced";
    }
    bits.skip(1); // direct_8x8_inference_flag
    if (width_mbs > kMaxDimension / 16 || height_units > kMaxDimension / 16) {
        return "h264_sps:size";
    }
    info.coded_width = width_mbs * 16;
    info.coded_height = height_units * 16;
    // MaxDpbFrames of the level at this size: max_num_ref_frames and the VUI's
    // max_dec_frame_buffering may not exceed it, and an unknown level is no proof.
    const bool level_1b = info.level_idc == 11 && (constraints & 0x10U) != 0
        && (info.profile_idc == 66 || info.profile_idc == 77 || info.profile_idc == 88);
    const std::uint32_t level_mbs = h264_max_dpb_mbs(info.level_idc, level_1b);
    const std::uint32_t max_dpb_frames = std::min(level_mbs / (width_mbs * height_units), 16U);
    require(sound, level_mbs != 0 && references <= max_dpb_frames);
    info.visible = Rect{0, 0, info.coded_width, info.coded_height};
    if (bits.flag()) { // frame_cropping_flag
        const std::uint32_t left = bits.ue();
        const std::uint32_t right = bits.ue();
        const std::uint32_t top = bits.ue();
        const std::uint32_t bottom = bits.ue();
        if (!apply_crop(info, left, right, top, bottom, 2, 2)) {
            return "h264_sps:crop";
        }
    }
    const bool vui = bits.flag(); // vui_parameters_present_flag
    if (vui && !vui_colour(bits, info.colour, sound)) {
        return "h264_sps:vui";
    }
    if (!bits.good()) {
        return "h264_sps:truncated";
    }
    // The rest is read on a copy: damage there only leaves the verdict unproven.
    Bits tail = bits;
    if (vui) {
        sps.order.max_num_reorder = h264_vui_tail(tail, references, max_dpb_frames, sound);
    }
    if (sound && tail.complete()) {
        // POC type 2 is output in decode order by definition. A baseline
        // profile_idc is not: it bars B slices, but POC types 0 and 1 may still
        // put I and P pictures out of decode order.
        const bool in_order = order == 2 || sps.order.max_num_reorder == std::uint32_t{0};
        sps.dpb = !in_order ? DpbVerdict::may_reorder
            : references > 1 ? DpbVerdict::several_references
                             : DpbVerdict::skippable;
    }
    return std::nullopt;
}

// profile_tier_level(1, max_sub_layers_minus1). `sound` also needs the reserved
// values to be absent: a profile space other than 0, a profile this parser does
// not know, reserved bits that are set (for the profiles that define none).
void profile_tier_level(Bits& bits, std::uint32_t sub_layers_minus1, SequenceInfo& info, bool& sound) {
    require(sound, bits.u(2) == 0); // general_profile_space
    bits.skip(1);                   // general_tier_flag
    info.profile_idc = static_cast<std::uint8_t>(bits.u(5));
    require(sound, info.profile_idc >= 1 && info.profile_idc <= 11);
    bits.skip(32 + 4); // compatibility flags, source flags
    // 43 reserved bits and inbld/reserved: constraint flags from profile 4 on.
    // Both are read whatever the first holds: the 44 bits are all there, and the
    // level that follows is at a fixed place.
    const std::uint32_t reserved_high = bits.u(32);
    const std::uint32_t reserved_low = bits.u(12);
    require(sound, (reserved_high == 0 && reserved_low == 0) || info.profile_idc > 3);
    info.level_idc = static_cast<std::uint8_t>(bits.u(8));
    std::array<bool, 8> profile{};
    std::array<bool, 8> level{};
    for (std::uint32_t i = 0; i < sub_layers_minus1; ++i) {
        profile[i] = bits.flag();
        level[i] = bits.flag();
    }
    if (sub_layers_minus1 > 0) {
        for (std::uint32_t i = sub_layers_minus1; i < 8; ++i) {
            require(sound, bits.u(2) == 0); // reserved_zero_2bits
        }
    }
    for (std::uint32_t i = 0; i < sub_layers_minus1; ++i) {
        if (profile[i]) {
            bits.skip(88);
        }
        if (level[i]) {
            bits.skip(8);
        }
    }
}

void scaling_list_data(Bits& bits, bool& sound) {
    for (unsigned size = 0; size < 4; ++size) {
        for (unsigned matrix = 0; matrix < 6; matrix += size == 3 ? 3U : 1U) {
            if (!bits.flag()) { // scaling_list_pred_mode_flag
                // scaling_list_pred_matrix_id_delta: back to an earlier matrix.
                require(sound, bits.ue() <= (size == 3 ? matrix / 3U : matrix));
                continue;
            }
            const unsigned coefficients = std::min(64U, 1U << (4U + (size << 1U)));
            if (size > 1) {
                const std::int32_t dc = bits.se(); // scaling_list_dc_coef_minus8
                require(sound, dc >= -7 && dc <= 247);
            }
            for (unsigned i = 0; i < coefficients && bits.good(); ++i) {
                const std::int32_t delta = bits.se(); // scaling_list_delta_coef
                require(sound, delta >= -128 && delta <= 127);
            }
        }
    }
}

// One short-term reference picture set: DeltaPocS0 and DeltaPocS1 of H.265
// §7.4.8, nearest picture first.
struct RefSet final {
    std::vector<std::int32_t> negative;
    std::vector<std::int32_t> positive;
};

// st_ref_pic_set() of every set of the SPS. `largest` gets the most pictures any
// one set holds. A set longer than the picture buffer (`buffering_minus1`, of
// the highest sub-layer) cannot be kept beside the current picture: `sound`.
bool short_term_ref_pic_sets(Bits& bits, std::uint32_t count, std::uint32_t buffering_minus1, std::uint32_t& largest,
                             bool& sound) {
    std::vector<RefSet> sets;
    sets.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        RefSet set;
        if (index != 0 && bits.flag()) { // inter_ref_pic_set_prediction_flag
            const RefSet& ref = sets.back();
            const bool negative_step = bits.flag(); // delta_rps_sign
            const std::uint32_t abs_minus1 = bits.ue();
            require(sound, abs_minus1 <= 32767);
            const std::int32_t step = static_cast<std::int32_t>(std::min(abs_minus1, 32767U)) + 1;
            const std::int32_t delta_rps = negative_step ? -step : step;
            const std::size_t count0 = ref.negative.size();
            const std::size_t count1 = ref.positive.size();
            // use_delta_flag[j] of each entry of the reference set, then of
            // deltaRps itself (j == NumDeltaPocs[RefRpsIdx]).
            std::vector<bool> use(count0 + count1 + 1);
            for (std::size_t j = 0; j < use.size() && bits.good(); ++j) {
                const bool used = bits.flag(); // used_by_curr_pic_flag
                use[j] = used || bits.flag();  // use_delta_flag, inferred 1 when used
            }
            // (7-61) and (7-62): an entry whose shifted POC is 0 is in neither list.
            for (std::size_t j = count1; j-- > 0;) {
                const std::int32_t poc = ref.positive[j] + delta_rps;
                if (poc < 0 && use[count0 + j]) {
                    set.negative.push_back(poc);
                }
            }
            if (delta_rps < 0 && use[count0 + count1]) {
                set.negative.push_back(delta_rps);
            }
            for (std::size_t j = 0; j < count0; ++j) {
                const std::int32_t poc = ref.negative[j] + delta_rps;
                if (poc < 0 && use[j]) {
                    set.negative.push_back(poc);
                }
            }
            for (std::size_t j = count0; j-- > 0;) {
                const std::int32_t poc = ref.negative[j] + delta_rps;
                if (poc > 0 && use[j]) {
                    set.positive.push_back(poc);
                }
            }
            if (delta_rps > 0 && use[count0 + count1]) {
                set.positive.push_back(delta_rps);
            }
            for (std::size_t j = 0; j < count1; ++j) {
                const std::int32_t poc = ref.positive[j] + delta_rps;
                if (poc > 0 && use[count0 + j]) {
                    set.positive.push_back(poc);
                }
            }
        } else {
            const std::uint32_t negative = bits.ue();
            const std::uint32_t positive = bits.ue();
            if (negative > 16 || positive > 16) {
                return false;
            }
            require(sound, negative <= buffering_minus1
                               && positive <= buffering_minus1 - std::min(negative, buffering_minus1));
            std::int32_t poc = 0;
            for (std::uint32_t i = 0; i < negative; ++i) {
                const std::uint32_t step = bits.ue(); // delta_poc_s0_minus1
                require(sound, step <= 32767);
                poc -= static_cast<std::int32_t>(std::min(step, 32767U)) + 1;
                set.negative.push_back(poc);
                bits.skip(1); // used_by_curr_pic_s0_flag
            }
            poc = 0;
            for (std::uint32_t i = 0; i < positive; ++i) {
                const std::uint32_t step = bits.ue(); // delta_poc_s1_minus1
                require(sound, step <= 32767);
                poc += static_cast<std::int32_t>(std::min(step, 32767U)) + 1;
                set.positive.push_back(poc);
                bits.skip(1); // used_by_curr_pic_s1_flag
            }
        }
        const auto total = static_cast<std::uint32_t>(set.negative.size() + set.positive.size());
        if (total > 32) {
            return false;
        }
        require(sound, total <= buffering_minus1);
        largest = std::max(largest, total);
        sets.push_back(std::move(set));
    }
    return bits.good();
}

// hrd_parameters(1, max_sub_layers_minus1) of the H.265 VUI (E.2.2), skipped.
bool h265_hrd(Bits& bits, std::uint32_t sub_layers_minus1) {
    const bool nal = bits.flag();
    const bool vcl = bits.flag();
    bool sub_picture = false;
    if (nal || vcl) {
        sub_picture = bits.flag();
        if (sub_picture) {
            bits.skip(19); // tick divisor, two lengths and their SEI flag
        }
        bits.skip(8); // bit_rate_scale, cpb_size_scale
        if (sub_picture) {
            bits.skip(4); // cpb_size_du_scale
        }
        bits.skip(15); // three 5-bit length fields
    }
    for (std::uint32_t layer = 0; layer <= sub_layers_minus1 && bits.good(); ++layer) {
        const bool fixed = bits.flag();           // fixed_pic_rate_general_flag
        const bool within = fixed || bits.flag(); // fixed_pic_rate_within_cvs_flag
        bool low_delay = false;
        if (within) {
            if (bits.ue() > 2047) { // elemental_duration_in_tc_minus1
                return false;
            }
        } else {
            low_delay = bits.flag();
        }
        const std::uint32_t count = low_delay ? 1U : bits.ue() + 1; // cpb_cnt_minus1 + 1
        if (count == 0 || count > 32) {
            return false;
        }
        const std::uint32_t schedules = (nal ? count : 0U) + (vcl ? count : 0U);
        for (std::uint32_t i = 0; i < schedules && bits.good(); ++i) {
            bits.ue(); // bit_rate_value_minus1
            bits.ue(); // cpb_size_value_minus1
            if (sub_picture) {
                bits.ue(); // cpb_size_du_value_minus1
                bits.ue(); // bit_rate_du_value_minus1
            }
            bits.skip(1); // cbr_flag
        }
    }
    return bits.good();
}

// The H.265 VUI after the chroma location (E.2.1), to its end.
bool h265_vui_tail(Bits& bits, std::uint32_t sub_layers_minus1) {
    bool sound = true;
    bits.skip(3); // neutral_chroma_indication, field_seq, frame_field_info_present
    if (bits.flag()) { // default_display_window_flag
        for (unsigned i = 0; i < 4; ++i) {
            bits.ue();
        }
    }
    if (bits.flag()) { // vui_timing_info_present_flag
        const std::uint32_t units = bits.u(32);
        const std::uint32_t scale = bits.u(32);
        require(sound, units != 0 && scale != 0);
        if (bits.flag()) { // vui_poc_proportional_to_timing_flag
            bits.ue();
        }
        if (bits.flag() && !h265_hrd(bits, sub_layers_minus1)) { // vui_hrd_parameters_present_flag
            return false;
        }
    }
    if (bits.flag()) { // bitstream_restriction_flag
        bits.skip(3);  // tiles_fixed_structure, motion_vectors_over_pic_boundaries, restricted_ref_pic_lists
        require(sound, bits.ue() <= 4095); // min_spatial_segmentation_idc
        for (unsigned i = 0; i < 4; ++i) {
            // max_bytes_per_pic_denom, max_bits_per_min_cu_denom and the two
            // log2_max_mv_length fields: none exceeds 16.
            require(sound, bits.ue() <= 16);
        }
    }
    return sound && bits.good();
}

std::optional<std::string> h265_sps(std::span<const std::uint8_t> payload, ParsedSps& sps) {
    SequenceInfo& info = sps.sequence;
    bool sound = true; // for the DPB verdict only
    Bits bits(payload);
    sps.vps_id = bits.u(4); // sps_video_parameter_set_id
    const std::uint32_t sub_layers_minus1 = bits.u(3);
    if (sub_layers_minus1 > 6) {
        return "h265_sps:sub_layers";
    }
    // sps_temporal_id_nesting_flag: 1 when there is a single sub-layer.
    require(sound, bits.flag() || sub_layers_minus1 > 0);
    profile_tier_level(bits, sub_layers_minus1, info, sound);
    sps.id = bits.ue(); // sps_seq_parameter_set_id
    require(sound, sps.id <= 15);
    if (bits.ue() != 1) {
        return "h265_sps:chroma_format";
    }
    info.coded_width = bits.ue();
    info.coded_height = bits.ue();
    if (info.coded_width == 0 || info.coded_height == 0 || info.coded_width > kMaxDimension
        || info.coded_height > kMaxDimension) {
        return "h265_sps:size";
    }
    info.visible = Rect{0, 0, info.coded_width, info.coded_height};
    if (bits.flag()) { // conformance_window_flag
        const std::uint32_t left = bits.ue();
        const std::uint32_t right = bits.ue();
        const std::uint32_t top = bits.ue();
        const std::uint32_t bottom = bits.ue();
        if (!apply_crop(info, left, right, top, bottom, 2, 2)) {
            return "h265_sps:crop";
        }
    }
    const std::uint32_t luma = bits.ue();
    const std::uint32_t chroma = bits.ue();
    if (luma != chroma || luma > 8) {
        return "h265_sps:bit_depth";
    }
    info.bit_depth = static_cast<std::uint8_t>(8 + luma);
    const std::uint32_t poc_bits = bits.ue() + 4;
    if (poc_bits > 16) {
        return "h265_sps:poc_bits";
    }
    const bool ordering_all = bits.flag();
    // The largest over every signalled sub-layer, for the DPB verdict.
    std::uint32_t most_buffered = 0;
    std::uint32_t most_reordered = 0;
    std::uint32_t highest_buffering = 0;
    for (std::uint32_t i = ordering_all ? 0 : sub_layers_minus1; i <= sub_layers_minus1; ++i) {
        const std::uint32_t buffering = bits.ue(); // sps_max_dec_pic_buffering_minus1
        const std::uint32_t reorder = bits.ue();   // sps_max_num_reorder_pics
        bits.ue();                                 // sps_max_latency_increase_plus1
        // In range, and neither shrinks towards the higher sub-layers.
        require(sound, buffering < 16 && reorder <= buffering && buffering >= most_buffered
                           && reorder >= most_reordered);
        most_buffered = std::max(most_buffered, buffering);
        most_reordered = std::max(most_reordered, reorder);
        if (i == sub_layers_minus1) { // the highest sub-layer: what a full decode outputs
            highest_buffering = buffering;
            sps.order.max_references = buffering;
            sps.order.max_num_reorder = bits.good() && buffering < 16 && reorder <= buffering
                ? std::optional<std::uint32_t>{reorder}
                : std::nullopt;
        }
    }
    // Block sizes and transform depths (7.4.3.2.1): CTB 16 to 64, a minimum
    // coding block of 8 or more that the picture is a multiple of, transform
    // blocks smaller than the minimum coding block and at most 32.
    const std::uint32_t min_cb_minus3 = bits.ue();
    const std::uint32_t cb_range = bits.ue();
    const std::uint32_t min_tb_minus2 = bits.ue();
    const std::uint32_t tb_range = bits.ue();
    const std::uint32_t depth_inter = bits.ue();
    const std::uint32_t depth_intra = bits.ue();
    require(sound, min_cb_minus3 <= 3 && cb_range <= 3 && min_tb_minus2 <= 4 && tb_range <= 4);
    const std::uint32_t min_cb_log2 = std::min(min_cb_minus3, 3U) + 3;
    const std::uint32_t ctb_log2 = min_cb_log2 + std::min(cb_range, 3U);
    const std::uint32_t min_tb_log2 = std::min(min_tb_minus2, 4U) + 2;
    require(sound, ctb_log2 >= 4 && ctb_log2 <= 6 && min_tb_log2 < min_cb_log2
                       && min_tb_log2 + std::min(tb_range, 4U) <= std::min(ctb_log2, 5U)
                       && depth_inter <= ctb_log2 - std::min(min_tb_log2, ctb_log2)
                       && depth_intra <= ctb_log2 - std::min(min_tb_log2, ctb_log2)
                       && info.coded_width % (1U << min_cb_log2) == 0 && info.coded_height % (1U << min_cb_log2) == 0);
    // The level bounds the picture and, with it, the picture buffer.
    const std::uint32_t max_luma_ps = h265_max_luma_ps(info.level_idc);
    const std::uint64_t luma_samples = std::uint64_t{info.coded_width} * info.coded_height;
    require(sound, max_luma_ps != 0 && luma_samples <= max_luma_ps
                       && most_buffered + 1 <= h265_max_dpb_size(static_cast<std::uint32_t>(luma_samples), max_luma_ps));
    if (bits.flag() && bits.flag()) { // scaling_list_enabled, sps_scaling_list_data_present
        scaling_list_data(bits, sound);
    }
    bits.skip(2);      // amp_enabled, sample_adaptive_offset_enabled
    if (bits.flag()) { // pcm_enabled_flag
        const std::uint32_t luma_depth = bits.u(4) + 1; // pcm_sample_bit_depth_luma_minus1
        const std::uint32_t chroma_depth = bits.u(4) + 1;
        require(sound, luma_depth <= 8U + luma && chroma_depth <= 8U + luma);
        const std::uint32_t pcm_min_minus3 = bits.ue(); // log2_min_pcm_luma_coding_block_size_minus3
        const std::uint32_t pcm_range = bits.ue();
        bits.skip(1); // pcm_loop_filter_disabled_flag
        const std::uint32_t pcm_min = std::min(pcm_min_minus3, 3U) + 3;
        require(sound, pcm_min_minus3 <= 3 && pcm_range <= 3 && pcm_min >= std::min(min_cb_log2, 5U)
                           && pcm_min + std::min(pcm_range, 3U) <= std::min(ctb_log2, 5U));
    }
    const std::uint32_t sets = bits.ue();
    std::uint32_t largest_set = 0;
    if (sets > 64 || !short_term_ref_pic_sets(bits, sets, highest_buffering, largest_set, sound)) {
        return "h265_sps:ref_pic_sets";
    }
    const bool long_term = bits.flag(); // long_term_ref_pics_present_flag
    if (long_term) {
        const std::uint32_t count = bits.ue();
        if (count > 32) {
            return "h265_sps:long_term";
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            bits.skip(poc_bits + 1);
        }
    }
    bits.skip(2); // sps_temporal_mvp_enabled, strong_intra_smoothing_enabled
    const bool vui = bits.flag(); // vui_parameters_present_flag
    if (vui && !vui_colour(bits, info.colour, sound)) {
        return "h265_sps:vui";
    }
    if (!bits.good()) {
        return "h265_sps:truncated";
    }
    // The rest is read on a copy: damage there only leaves the verdict unproven.
    Bits tail = bits;
    if (vui) {
        require(sound, h265_vui_tail(tail, sub_layers_minus1));
    }
    // sps_extension_present_flag: no extension is followed here (some, such as
    // screen content coding's, add reference pictures).
    require(sound, !tail.flag());
    if (sound && tail.complete()) {
        // One reference: at most one picture kept beside the current one at any
        // sub-layer, no set naming two, and no long-term references.
        sps.dpb = most_reordered != 0 ? DpbVerdict::may_reorder
            : most_buffered > 1 || largest_set > 1 || long_term ? DpbVerdict::several_references
                                                                : DpbVerdict::skippable;
    }
    return std::nullopt;
}

// The default active reference counts of an H.265 PPS: one in each list, or
// the stream may predict from more than one reference.
DpbVerdict h265_pps_references(std::span<const std::uint8_t> payload) {
    Bits bits(payload.first(std::min<std::size_t>(payload.size(), 64)));
    bits.ue();    // pps_pic_parameter_set_id
    bits.ue();    // pps_seq_parameter_set_id
    bits.skip(7); // dependent segments, output flag, extra header bits (3), sign hiding, cabac init
    const std::uint32_t list0 = bits.ue(); // num_ref_idx_l0_default_active_minus1
    const std::uint32_t list1 = bits.ue(); // num_ref_idx_l1_default_active_minus1
    if (!bits.good() || list0 > 14 || list1 > 14) {
        return DpbVerdict::unproven;
    }
    return list0 != 0 || list1 != 0 ? DpbVerdict::several_references : DpbVerdict::skippable;
}

// The fields of a base-layer slice header that tell one picture from the next.
struct SliceHead final {
    bool readable{};   // the first field was read
    bool at_start{};   // H.264 first_mb_in_slice 0; H.265 first_slice_segment_in_pic_flag
    // H.264 (§7.4.1.2.4) only:
    bool identified{}; // pic_parameter_set_id was read
    bool complete{};   // so were frame_num and the picture order fields
    bool idr{};
    bool reference{}; // nal_ref_idc is not 0
    bool redundant{}; // its PPS allows redundant slices
    std::uint32_t redundant_pic_cnt{}; // 0 for a primary slice, and when not read
    std::uint32_t pps_id{};
    std::uint32_t frame_num{};
    std::uint32_t idr_pic_id{};
    std::uint32_t poc_lsb{};
    std::int32_t delta_bottom{};
    std::array<std::int32_t, 2> delta{};
};

// A later data partition or an unreadable header is not `readable`.
SliceHead slice_head(bool h264, unsigned type, std::uint8_t nal_header, std::span<const std::uint8_t> payload,
                     const SliceContext& context) {
    SliceHead head;
    Bits bits(payload.first(std::min<std::size_t>(payload.size(), 64)));
    if (!h264) {
        head.at_start = bits.flag();
        head.readable = bits.good();
        return head;
    }
    if (type != 1 && type != 2 && type != 5) {
        return head;
    }
    const std::uint32_t first_mb = bits.ue();
    head.readable = bits.good();
    head.at_start = head.readable && first_mb == 0;
    bits.ue(); // slice_type
    head.pps_id = bits.ue();
    head.identified = bits.good();
    head.idr = type == 5;
    head.reference = ((nal_header >> 5U) & 3U) != 0;
    const auto pps = context.pps.find(head.pps_id);
    const auto sps = pps != context.pps.end() ? context.sps.find(pps->second.sps_id) : context.sps.end();
    head.redundant = pps != context.pps.end() && pps->second.redundant_slices;
    if (!head.identified || sps == context.sps.end()) {
        return head;
    }
    // Interlaced SPS and separate colour planes are outside v1: no field_pic_flag
    // or colour_plane_id.
    head.frame_num = bits.u(sps->second.frame_num_bits);
    if (head.idr) {
        head.idr_pic_id = bits.ue();
    }
    if (sps->second.poc_type == 0) {
        head.poc_lsb = bits.u(sps->second.poc_lsb_bits);
        if (pps->second.bottom_poc_present) {
            head.delta_bottom = bits.se();
        }
    } else if (sps->second.poc_type == 1 && !sps->second.delta_always_zero) {
        head.delta[0] = bits.se();
        if (pps->second.bottom_poc_present) {
            head.delta[1] = bits.se();
        }
    }
    // `complete` covers the picture identity only: a header cut off inside
    // redundant_pic_cnt still shows a picture boundary. Such a slice counts as
    // primary, since an unread count proves nothing about it.
    head.complete = bits.good();
    if (pps->second.redundant_pic_cnt_present) {
        const std::uint32_t count = bits.ue();
        head.redundant_pic_cnt = bits.good() ? count : 0;
    }
    return head;
}

// H.264 §7.4.1.2.4: whether `head` is the first slice of a new picture after the
// slice `previous`. A second slice at macroblock 0 (`picture_has_start`) starts
// one too: a picture covers each macroblock once, unless redundant slices exist.
bool h264_new_picture(const SliceHead& previous, const SliceHead& head, bool picture_has_start) {
    // §7.4.1.2.4 compares primary coded slices: a redundant slice (redundant_pic_cnt
    // above 0) may use another PPS and repeats macroblocks, and starts nothing.
    if (!previous.readable || !head.readable || head.redundant_pic_cnt != 0) {
        return false;
    }
    if (previous.idr != head.idr || previous.reference != head.reference
        || (previous.identified && head.identified && previous.pps_id != head.pps_id)) {
        return true;
    }
    if (previous.complete && head.complete
        && (previous.frame_num != head.frame_num || (head.idr && previous.idr_pic_id != head.idr_pic_id)
            || previous.poc_lsb != head.poc_lsb || previous.delta_bottom != head.delta_bottom
            || previous.delta != head.delta)) {
        return true;
    }
    return head.at_start && picture_has_start && !head.redundant;
}

// pic_parameter_set_id, seq_parameter_set_id, the flag that adds picture order
// fields to the slice headers and whether redundant slices may exist. Slice
// groups (FMO, H.264 §7.3.2.2) are read past to reach redundant_pic_cnt_present_flag;
// a PPS whose slice-group syntax cannot be read is not kept.
void remember_h264_pps(std::span<const std::uint8_t> payload, SliceContext& context) {
    constexpr std::uint32_t kMaxMapUnits = 139264; // the largest MaxFS of Table A-1
    Bits bits(payload.first(std::min<std::size_t>(payload.size(), 32768)));
    const std::uint32_t id = bits.ue();
    const std::uint32_t sps_id = bits.ue();
    bits.skip(1); // entropy_coding_mode_flag
    const bool bottom = bits.flag();
    const std::uint32_t groups_minus1 = bits.ue(); // num_slice_groups_minus1
    bool readable = groups_minus1 <= 7;
    if (readable && groups_minus1 > 0) {
        const std::uint32_t map_type = bits.ue();
        if (map_type == 0) {
            for (std::uint32_t group = 0; group <= groups_minus1; ++group) {
                bits.ue(); // run_length_minus1
            }
        } else if (map_type == 2) {
            for (std::uint32_t group = 0; group < groups_minus1; ++group) {
                bits.ue(); // top_left
                bits.ue(); // bottom_right
            }
        } else if (map_type >= 3 && map_type <= 5) {
            bits.skip(1); // slice_group_change_direction_flag
            bits.ue();    // slice_group_change_rate_minus1
        } else if (map_type == 6) {
            const std::uint32_t units_minus1 = bits.ue(); // pic_size_in_map_units_minus1
            unsigned width = 0;
            while ((1U << width) < groups_minus1 + 1) {
                ++width; // Ceil(Log2(num_slice_groups_minus1 + 1))
            }
            readable = units_minus1 < kMaxMapUnits;
            for (std::uint32_t unit = 0; readable && unit <= units_minus1 && bits.good(); ++unit) {
                bits.skip(width); // slice_group_id
            }
        } else if (map_type != 1) {
            readable = false; // slice_group_map_type above 6
        }
    }
    bits.ue();    // num_ref_idx_l0_default_active_minus1
    bits.ue();    // num_ref_idx_l1_default_active_minus1
    bits.skip(3); // weighted_pred_flag, weighted_bipred_idc
    bits.se();    // pic_init_qp_minus26
    bits.se();    // pic_init_qs_minus26
    bits.se();    // chroma_qp_index_offset
    bits.skip(2); // deblocking_filter_control_present_flag, constrained_intra_pred_flag
    const bool count_present = bits.flag(); // redundant_pic_cnt_present_flag
    if (id <= 255) {
        context.pps.erase(id);
        if (readable && bits.good() && sps_id <= 31) {
            context.pps[id] = SliceContext::Pps{sps_id, bottom, count_present, count_present};
        }
    }
}

// A NAL header (`nal`, at least the whole header) a base-layer decoder would
// skip or reject: forbidden_zero_bit set; for H.265 also a nuh_layer_id other
// than 0 or a nuh_temporal_id_plus1 of 0. One rule for slices and sets alike.
bool foreign_header(bool h264, const std::uint8_t* nal) {
    return (nal[0] & 0x80U) != 0
        || (!h264 && ((nal[0] & 0x01U) != 0 || (nal[1] & 0xf8U) != 0 || (nal[1] & 0x07U) == 0));
}

// The parameter sets an access unit has carried so far, by ID, and whether
// every slice found its chain among them.
class References final {
public:
    struct Sps {
        std::uint32_t vps{};
        SequenceInfo info{};
        SpsOrder order{};
    };

    explicit References(bool h264) : h264_(h264) {}

    // A NAL a base-layer decoder would skip or reject: nothing is proven.
    void unresolved() { unresolved_ = true; }
    std::optional<std::uint32_t> vps(std::span<const std::uint8_t> payload) {
        Bits bits(payload);
        const std::uint32_t id = bits.u(4);
        if (!bits.good()) {
            return std::nullopt;
        }
        vps_.insert(id);
        return id;
    }
    void sps(const ParsedSps& parsed) {
        if (parsed.id <= (h264_ ? 31U : 15U)) {
            sps_[parsed.id] = Sps{parsed.vps_id, parsed.sequence, parsed.order};
        }
    }
    // Counts only behind the SPS (and, H.265, that SPS's VPS) it references.
    std::optional<std::uint32_t> pps(std::span<const std::uint8_t> payload) {
        Bits bits(payload.first(std::min(payload.size(), kHeaderBytes)));
        const std::uint32_t id = bits.ue();
        const std::uint32_t sps_id = bits.ue();
        if (!bits.good() || id > (h264_ ? 255U : 63U)) {
            return std::nullopt;
        }
        const auto sps = sps_.find(sps_id);
        if (sps != sps_.end() && (h264_ || vps_.count(sps->second.vps) != 0)) {
            pps_[id] = sps_id;
        } else {
            pps_.erase(id);
        }
        return id;
    }
    // Every PPS ID a slice named, resolved or not.
    void slice(unsigned type, std::span<const std::uint8_t> payload, std::set<std::uint32_t>& named) {
        Bits bits(payload.first(std::min(payload.size(), kHeaderBytes)));
        std::uint32_t id = 0;
        if (h264_) {
            if (type != 1 && type != 5) {
                return unresolved(); // data partitions: not a stream v1 follows
            }
            bits.ue(); // first_mb_in_slice
            bits.ue(); // slice_type
            id = bits.ue();
        } else {
            if (type > 21 || (type > 9 && type < 16)) {
                return unresolved(); // reserved: the header syntax is unknown
            }
            bits.skip(1); // first_slice_segment_in_pic_flag
            if (type >= 16) {
                bits.skip(1); // no_output_of_prior_pics_flag
            }
            id = bits.ue(); // slice_pic_parameter_set_id
        }
        if (bits.good()) {
            named.insert(id);
        }
        const auto pps = bits.good() ? pps_.find(id) : pps_.end();
        const auto sps = pps != pps_.end() ? sps_.find(pps->second) : sps_.end();
        if (sps == sps_.end() || (!h264_ && vps_.count(sps->second.vps) == 0)) {
            return unresolved();
        }
        if (active_ && active_->info != sps->second.info) {
            return unresolved();
        }
        active_ = sps->second;
    }
    // The PPS IDs whose SPS (and, H.265, VPS) were defined before them.
    [[nodiscard]] std::set<std::uint32_t> usable() const {
        std::set<std::uint32_t> ids;
        for (const auto& [id, sps] : pps_) {
            ids.insert(id);
        }
        return ids;
    }
    // The SPS all slices reference, when every one of them resolved.
    [[nodiscard]] std::optional<Sps> active() const {
        return unresolved_ ? std::nullopt : active_;
    }

private:
    static constexpr std::size_t kHeaderBytes = 64; // far past the IDs read here
    const bool h264_;
    std::set<std::uint32_t> vps_;
    std::map<std::uint32_t, Sps> sps_;
    std::map<std::uint32_t, std::uint32_t> pps_; // PPS ID -> SPS ID
    std::optional<Sps> active_;
    bool unresolved_{};
};

} // namespace

const char* dpb_verdict_name(DpbVerdict verdict) noexcept {
    switch (verdict) {
    case DpbVerdict::may_reorder: return "may_reorder";
    case DpbVerdict::several_references: return "several_references";
    case DpbVerdict::skippable: return "skippable";
    case DpbVerdict::unproven: break;
    }
    return "unproven";
}

AccessUnitInfo inspect_access_unit(protocol::VideoCodec codec, std::span<const std::uint8_t> data,
                                   SliceContext* slice_context) {
    AccessUnitInfo info;
    SliceContext local;
    SliceContext& slices = slice_context != nullptr ? *slice_context : local;
    const bool h264 = codec == protocol::VideoCodec::h264;
    if (!h264 && codec != protocol::VideoCodec::h265) {
        info.error = "codec";
        return info;
    }
    References references{h264};
    bool has_picture_start = false; // a base-layer picture has begun
    bool delimited = false;         // and an access unit delimiter followed it
    bool first_picture = true;      // it is the unit's first
    bool picture_at_start = false;  // and has a slice at macroblock 0
    SliceHead last;                 // the latest base-layer slice
    bool sps_seen = false;
    DpbVerdict dpb = DpbVerdict::skippable; // the weakest of the sets
    const auto misframed = [&info](PictureFraming framing) {
        if (info.framing == PictureFraming::whole) {
            info.framing = framing; // the first problem names it
        }
    };
    // (type, ID) of each entry of info.parameter_sets: a later definition of
    // an ID replaces the earlier one, as in the decoder.
    std::vector<std::pair<unsigned, std::optional<std::uint32_t>>> keys;
    constexpr std::array<std::uint8_t, 3> prefix{0, 0, 1};
    auto start = std::search(data.begin(), data.end(), prefix.begin(), prefix.end());
    // Only zero bytes may precede the first start code: anything else is the
    // rest of a NAL that began in an earlier unit.
    if (std::any_of(data.begin(), start, [](std::uint8_t byte) { return byte != 0; })) {
        misframed(PictureFraming::continuation);
    }
    while (start != data.end()) {
        const auto nal = start + 3;
        const auto next = std::search(nal, data.end(), prefix.begin(), prefix.end());
        const std::size_t header = h264 ? 1U : 2U;
        auto length = static_cast<std::size_t>(next - nal);
        while (length > 0 && *(nal + static_cast<std::ptrdiff_t>(length - 1)) == 0) {
            --length; // the next start code's zero_byte or trailing zeros, never NAL bytes
        }
        if (length < header) {
            references.unresolved(); // a start code without a whole NAL header
        } else {
            const unsigned type = h264 ? (*nal & 0x1fU) : ((*nal >> 1U) & 0x3fU);
            const bool vcl = h264 ? (type >= 1 && type <= 5) : type <= 31;
            info.has_picture = info.has_picture || vcl;
            const std::span<const std::uint8_t> payload{&*nal + header, length - header};
            const bool set = h264 ? (type == 7 || type == 8) : (type >= 32 && type <= 34);
            const bool foreign = foreign_header(h264, &*nal);
            std::optional<std::uint32_t> id;
            if (foreign && (vcl || set)) {
                references.unresolved();
            } else if (vcl) {
                references.slice(type, payload, info.slice_pps);
                const SliceHead head = slice_head(h264, type, *nal, payload, slices);
                if (has_picture_start
                    && (delimited || (h264 ? h264_new_picture(last, head, picture_at_start) : head.at_start))) {
                    if (first_picture && !picture_at_start) {
                        misframed(PictureFraming::continuation); // the first picture began in an earlier unit
                    }
                    misframed(PictureFraming::several_pictures);
                    first_picture = false;
                    picture_at_start = false;
                }
                picture_at_start = picture_at_start || (head.at_start && head.redundant_pic_cnt == 0);
                if (head.readable && head.redundant_pic_cnt == 0) {
                    last = head; // later slices are compared with a primary one
                }
                has_picture_start = true;
            } else if (type == (h264 ? 9U : 35U)) {
                delimited = delimited || has_picture_start;
            } else if (type == (h264 ? 8U : 34U)) {
                id = references.pps(payload);
                if (h264) {
                    remember_h264_pps(payload, slices);
                } else {
                    dpb = std::min(dpb, h265_pps_references(payload));
                }
            } else if (!h264 && type == 32) {
                id = references.vps(payload);
            }
            info.random_access = info.random_access || (h264 ? type == 5 : (type >= 16 && type <= 21));
            info.has_vps = info.has_vps || (!h264 && type == 32);
            info.has_pps = info.has_pps || type == (h264 ? 8U : 34U);
            if (type == (h264 ? 7U : 33U)) {
                info.has_sps = true;
                ParsedSps parsed;
                std::optional<std::string> error = payload.size() > kMaxSpsBytes
                    ? std::optional<std::string>{"sps_size"}
                    : (h264 ? h264_sps(payload, parsed) : h265_sps(payload, parsed));
                sps_seen = true;
                dpb = std::min(dpb, error || foreign ? DpbVerdict::unproven : parsed.dpb);
                if (!error) {
                    id = parsed.id;
                    if (!foreign) {
                        references.sps(parsed);
                        if (h264 && parsed.id <= 31) {
                            slices.sps[parsed.id] = parsed.slice;
                        }
                    }
                }
                if (error) {
                    info.error = std::move(error);
                } else if (info.sequence && *info.sequence != parsed.sequence) {
                    info.error = "conflicting_sps";
                } else {
                    info.sequence = parsed.sequence;
                    info.order = parsed.order;
                }
            }
            if (set) {
                // A parameter set after a picture's slices begins the next access
                // unit (H.264 §7.4.1.2.3, H.265 §7.4.2.4.4). Refused, so that a set
                // defined again after the picture cannot hide the one the picture
                // used from the checks made on the unit's final sets.
                if (has_picture_start) {
                    misframed(PictureFraming::several_pictures);
                }
                const std::pair<unsigned, std::optional<std::uint32_t>> key{type, id};
                if (const auto earlier = std::find(keys.begin(), keys.end(), key); id && earlier != keys.end()) {
                    info.parameter_sets.erase(info.parameter_sets.begin() + (earlier - keys.begin()));
                    keys.erase(earlier);
                }
                keys.push_back(key);
                info.parameter_sets.emplace_back(nal, nal + static_cast<std::ptrdiff_t>(length));
            }
        }
        start = next;
    }
    if (has_picture_start && first_picture && !picture_at_start) {
        misframed(PictureFraming::continuation); // no slice at macroblock 0
    }
    if (const auto active = references.active()) {
        info.references_resolved = true;
        info.sequence = active->info; // geometry and colour of the set actually used
        info.order = active->order;
    }
    info.dpb = sps_seen && !info.error ? dpb : DpbVerdict::unproven;
    return info;
}

std::set<std::uint32_t> usable_pps(protocol::VideoCodec codec,
                                   const std::vector<std::vector<std::uint8_t>>& parameter_sets) {
    const bool h264 = codec == protocol::VideoCodec::h264;
    if (!h264 && codec != protocol::VideoCodec::h265) {
        return {};
    }
    const std::size_t header = h264 ? 1U : 2U;
    References references{h264};
    // A decoder keeps sets by ID: VPS, then SPS, then PPS, whatever their order.
    for (const unsigned pass : {0U, 1U, 2U}) {
        for (const auto& nal : parameter_sets) {
            if (nal.size() < header || foreign_header(h264, nal.data())) {
                continue; // never a definition the decoder uses (as in inspect_access_unit)
            }
            const unsigned type = h264 ? (nal[0] & 0x1fU) : ((nal[0] >> 1U) & 0x3fU);
            const std::span<const std::uint8_t> payload{nal.data() + header, nal.size() - header};
            if (pass == 0 && !h264 && type == 32) {
                static_cast<void>(references.vps(payload));
            } else if (pass == 1 && type == (h264 ? 7U : 33U) && payload.size() <= kMaxSpsBytes) {
                ParsedSps parsed;
                if (!(h264 ? h264_sps(payload, parsed) : h265_sps(payload, parsed))) {
                    references.sps(parsed);
                }
            } else if (pass == 2 && type == (h264 ? 8U : 34U)) {
                static_cast<void>(references.pps(payload));
            }
        }
    }
    return references.usable();
}

} // namespace aa::consumer::gpu
