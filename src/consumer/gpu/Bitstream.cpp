// SPDX-License-Identifier: GPL-3.0-or-later
// Annex-B inspection from the ITU-T H.264 and H.265 syntax tables: NAL types,
// the SPS fields up to the VUI colour and chroma location, and the reorder
// depth (H.264 VUI bitstream_restriction, H.265 sps_max_num_reorder_pics).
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
        for (const std::uint8_t byte : ebsp) {
            if (zeros >= 2 && byte == 3) {
                zeros = 0;
                continue;
            }
            rbsp_.push_back(byte);
            zeros = byte == 0 ? zeros + 1 : 0;
        }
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

private:
    std::vector<std::uint8_t> rbsp_;
    std::size_t position_{};
    bool good_{true};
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

// The common start of the H.264 and H.265 VUI: aspect ratio, overscan, video
// signal type and chroma location.
bool vui_colour(Bits& bits, SignalledColour& colour) {
    if (bits.flag() && bits.u(8) == 255) { // aspect_ratio_info, Extended_SAR
        bits.skip(32);
    }
    if (bits.flag()) { // overscan_info_present_flag
        bits.skip(1);
    }
    if (bits.flag()) { // video_signal_type_present_flag
        bits.skip(3);  // video_format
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

// The H.264 VUI after the chroma location (E.1.1), up to and through
// bitstream_restriction: max_num_reorder_frames, or none when the restriction
// is absent, the VUI is cut short or the values are out of range. Works on a
// copy: a damaged tail only leaves the depth unknown.
std::optional<std::uint32_t> h264_vui_reorder(Bits bits) {
    if (bits.flag()) { // timing_info_present_flag
        bits.skip(65); // num_units_in_tick, time_scale, fixed_frame_rate_flag
    }
    const bool nal_hrd = bits.flag();
    if (nal_hrd && !h264_hrd(bits)) {
        return std::nullopt;
    }
    const bool vcl_hrd = bits.flag();
    if (vcl_hrd && !h264_hrd(bits)) {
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
        bits.ue(); // max_bytes_per_pic_denom .. log2_max_mv_length_vertical
    }
    const std::uint32_t reorder = bits.ue();
    const std::uint32_t buffering = bits.ue(); // max_dec_frame_buffering
    if (!bits.good() || buffering > 16 || reorder > buffering) {
        return std::nullopt;
    }
    return reorder;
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

std::optional<std::string> h264_sps(std::span<const std::uint8_t> payload, SequenceInfo& info, std::uint32_t& id) {
    Bits bits(payload);
    info.profile_idc = static_cast<std::uint8_t>(bits.u(8));
    bits.skip(8); // constraint flags
    info.level_idc = static_cast<std::uint8_t>(bits.u(8));
    id = bits.ue(); // seq_parameter_set_id
    switch (info.profile_idc) {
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
                    next = (last + bits.se() % 256 + 256) % 256;
                    last = next != 0 ? next : last;
                }
            }
        }
        break;
    }
    default: break;
    }
    bits.ue(); // log2_max_frame_num_minus4
    const std::uint32_t order = bits.ue();
    if (order == 0) {
        bits.ue();
    } else if (order == 1) {
        bits.skip(1);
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
    info.poc_type = static_cast<std::uint8_t>(order);
    bits.ue();    // max_num_ref_frames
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
    if (bits.flag()) { // vui_parameters_present_flag
        if (!vui_colour(bits, info.colour)) {
            return "h264_sps:vui";
        }
        info.max_num_reorder = h264_vui_reorder(bits);
    }
    return bits.good() ? std::nullopt : std::optional<std::string>{"h264_sps:truncated"};
}

// profile_tier_level(1, max_sub_layers_minus1).
void profile_tier_level(Bits& bits, std::uint32_t sub_layers_minus1, SequenceInfo& info) {
    bits.skip(3); // general_profile_space, general_tier_flag
    info.profile_idc = static_cast<std::uint8_t>(bits.u(5));
    bits.skip(32 + 4 + 44); // compatibility flags, source flags, constraint flags and inbld
    info.level_idc = static_cast<std::uint8_t>(bits.u(8));
    std::array<bool, 8> profile{};
    std::array<bool, 8> level{};
    for (std::uint32_t i = 0; i < sub_layers_minus1; ++i) {
        profile[i] = bits.flag();
        level[i] = bits.flag();
    }
    if (sub_layers_minus1 > 0) {
        for (std::uint32_t i = sub_layers_minus1; i < 8; ++i) {
            bits.skip(2);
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

void scaling_list_data(Bits& bits) {
    for (unsigned size = 0; size < 4; ++size) {
        for (unsigned matrix = 0; matrix < 6; matrix += size == 3 ? 3U : 1U) {
            if (!bits.flag()) { // scaling_list_pred_mode_flag
                bits.ue();
                continue;
            }
            const unsigned coefficients = std::min(64U, 1U << (4U + (size << 1U)));
            if (size > 1) {
                bits.se();
            }
            for (unsigned i = 0; i < coefficients && bits.good(); ++i) {
                bits.se();
            }
        }
    }
}

bool short_term_ref_pic_sets(Bits& bits, std::uint32_t count) {
    std::vector<std::uint32_t> deltas;
    deltas.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        std::uint32_t total = 0;
        if (index != 0 && bits.flag()) { // inter_ref_pic_set_prediction_flag
            bits.skip(1);                // delta_rps_sign
            bits.ue();                   // abs_delta_rps_minus1
            for (std::uint32_t j = 0; j <= deltas.back() && bits.good(); ++j) {
                const bool used = bits.flag();
                const bool use_delta = used || bits.flag();
                total += use_delta ? 1U : 0U;
            }
        } else {
            const std::uint32_t negative = bits.ue();
            const std::uint32_t positive = bits.ue();
            if (negative > 16 || positive > 16) {
                return false;
            }
            for (std::uint32_t i = 0; i < negative + positive; ++i) {
                bits.ue();
                bits.skip(1);
            }
            total = negative + positive;
        }
        if (total > 32) {
            return false;
        }
        deltas.push_back(total);
    }
    return bits.good();
}

std::optional<std::string> h265_sps(std::span<const std::uint8_t> payload, SequenceInfo& info, std::uint32_t& id,
                                    std::uint32_t& vps_id) {
    Bits bits(payload);
    vps_id = bits.u(4); // sps_video_parameter_set_id
    const std::uint32_t sub_layers_minus1 = bits.u(3);
    if (sub_layers_minus1 > 6) {
        return "h265_sps:sub_layers";
    }
    bits.skip(1); // sps_temporal_id_nesting_flag
    profile_tier_level(bits, sub_layers_minus1, info);
    id = bits.ue(); // sps_seq_parameter_set_id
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
    for (std::uint32_t i = ordering_all ? 0 : sub_layers_minus1; i <= sub_layers_minus1; ++i) {
        const std::uint32_t buffering = bits.ue(); // sps_max_dec_pic_buffering_minus1
        const std::uint32_t reorder = bits.ue();   // sps_max_num_reorder_pics
        bits.ue();                                 // sps_max_latency_increase_plus1
        if (i == sub_layers_minus1) { // the highest sub-layer: what a full decode outputs
            info.max_num_reorder = bits.good() && buffering < 16 && reorder <= buffering
                ? std::optional<std::uint32_t>{reorder}
                : std::nullopt;
        }
    }
    for (unsigned i = 0; i < 6; ++i) { // block size and transform depth fields
        bits.ue();
    }
    if (bits.flag() && bits.flag()) { // scaling_list_enabled, sps_scaling_list_data_present
        scaling_list_data(bits);
    }
    bits.skip(2);      // amp_enabled, sample_adaptive_offset_enabled
    if (bits.flag()) { // pcm_enabled_flag
        bits.skip(8);
        bits.ue();
        bits.ue();
        bits.skip(1);
    }
    const std::uint32_t sets = bits.ue();
    if (sets > 64 || !short_term_ref_pic_sets(bits, sets)) {
        return "h265_sps:ref_pic_sets";
    }
    if (bits.flag()) { // long_term_ref_pics_present_flag
        const std::uint32_t count = bits.ue();
        if (count > 32) {
            return "h265_sps:long_term";
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            bits.skip(poc_bits + 1);
        }
    }
    bits.skip(2); // sps_temporal_mvp_enabled, strong_intra_smoothing_enabled
    if (bits.flag() && !vui_colour(bits, info.colour)) {
        return "h265_sps:vui";
    }
    return bits.good() ? std::nullopt : std::optional<std::string>{"h265_sps:truncated"};
}

// The parameter sets an access unit has carried so far, by ID, and whether
// every slice found its chain among them.
class References final {
public:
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
    void sps(std::uint32_t id, std::uint32_t vps_id, const SequenceInfo& info) {
        if (id <= (h264_ ? 31U : 15U)) {
            sps_[id] = Sps{vps_id, info};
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
    void slice(unsigned type, std::span<const std::uint8_t> payload) {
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
        const auto pps = bits.good() ? pps_.find(id) : pps_.end();
        const auto sps = pps != pps_.end() ? sps_.find(pps->second) : sps_.end();
        if (sps == sps_.end() || (!h264_ && vps_.count(sps->second.vps) == 0)) {
            return unresolved();
        }
        if (active_ && *active_ != sps->second.info) {
            return unresolved();
        }
        active_ = sps->second.info;
    }
    // The SPS all slices reference, when every one of them resolved.
    [[nodiscard]] std::optional<SequenceInfo> active() const {
        return unresolved_ ? std::nullopt : active_;
    }

private:
    static constexpr std::size_t kHeaderBytes = 64; // far past the IDs read here
    struct Sps {
        std::uint32_t vps{};
        SequenceInfo info{};
    };
    const bool h264_;
    std::set<std::uint32_t> vps_;
    std::map<std::uint32_t, Sps> sps_;
    std::map<std::uint32_t, std::uint32_t> pps_; // PPS ID -> SPS ID
    std::optional<SequenceInfo> active_;
    bool unresolved_{};
};

} // namespace

bool never_reorders(protocol::VideoCodec codec, const SequenceInfo& sequence) noexcept {
    const bool no_reorder = sequence.max_num_reorder == std::uint32_t{0};
    switch (codec) {
    case protocol::VideoCodec::h264:
        return sequence.profile_idc == 66 || sequence.poc_type == std::uint8_t{2} || no_reorder;
    case protocol::VideoCodec::h265: return no_reorder;
    default: return false;
    }
}

AccessUnitInfo inspect_access_unit(protocol::VideoCodec codec, std::span<const std::uint8_t> data) {
    AccessUnitInfo info;
    const bool h264 = codec == protocol::VideoCodec::h264;
    if (!h264 && codec != protocol::VideoCodec::h265) {
        info.error = "codec";
        return info;
    }
    References references{h264};
    // (type, ID) of each entry of info.parameter_sets: a later definition of
    // an ID replaces the earlier one, as in the decoder.
    std::vector<std::pair<unsigned, std::optional<std::uint32_t>>> keys;
    constexpr std::array<std::uint8_t, 3> prefix{0, 0, 1};
    auto start = std::search(data.begin(), data.end(), prefix.begin(), prefix.end());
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
            // forbidden_zero_bit; H.265 also nuh_layer_id 0 and a temporal ID.
            const bool foreign = (*nal & 0x80U) != 0
                || (!h264 && ((*nal & 0x01U) != 0 || (*(nal + 1) & 0xf8U) != 0 || (*(nal + 1) & 0x07U) == 0));
            std::optional<std::uint32_t> id;
            if (foreign && (vcl || set)) {
                references.unresolved();
            } else if (vcl) {
                references.slice(type, payload);
            } else if (type == (h264 ? 8U : 34U)) {
                id = references.pps(payload);
            } else if (!h264 && type == 32) {
                id = references.vps(payload);
            }
            info.random_access = info.random_access || (h264 ? type == 5 : (type >= 16 && type <= 21));
            info.has_vps = info.has_vps || (!h264 && type == 32);
            info.has_pps = info.has_pps || type == (h264 ? 8U : 34U);
            if (type == (h264 ? 7U : 33U)) {
                info.has_sps = true;
                SequenceInfo sequence;
                std::uint32_t sps_id = 0;
                std::uint32_t vps_id = 0;
                std::optional<std::string> error = payload.size() > kMaxSpsBytes
                    ? std::optional<std::string>{"sps_size"}
                    : (h264 ? h264_sps(payload, sequence, sps_id) : h265_sps(payload, sequence, sps_id, vps_id));
                if (!error) {
                    id = sps_id;
                    if (!foreign) {
                        references.sps(sps_id, vps_id, sequence);
                    }
                }
                if (error) {
                    info.error = std::move(error);
                } else if (info.sequence && *info.sequence != sequence) {
                    info.error = "conflicting_sps";
                } else {
                    info.sequence = sequence;
                }
            }
            if (set) {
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
    if (const auto active = references.active()) {
        info.references_resolved = true;
        info.sequence = active; // geometry and colour of the set actually used
    }
    return info;
}

} // namespace aa::consumer::gpu
