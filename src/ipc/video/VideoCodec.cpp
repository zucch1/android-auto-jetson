// SPDX-License-Identifier: GPL-3.0-or-later
#include <aa/ipc/VideoSocket.hpp>

#include <algorithm>
#include <limits>

namespace aa::ipc {
namespace {

void put(std::span<std::uint8_t> out, std::size_t offset, std::uint64_t value,
         unsigned size) noexcept {
    for (unsigned i = 0; i < size; ++i) {
        out[offset + i] = static_cast<std::uint8_t>(value >> (8 * (size - i - 1)));
    }
}

template <unsigned size>
std::uint64_t get(std::span<const std::uint8_t> in, std::size_t offset) noexcept {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) {
        value = (value << 8) | in[offset + i];
    }
    return value;
}

Error malformed() noexcept { return Error{ErrorCode::transport_malformed_frame}; }
Error oversize() noexcept { return Error{ErrorCode::transport_oversize_frame}; }

} // namespace

void encode_frame_header(std::span<std::uint8_t> record_prefix,
                         const VideoFrameHeader& header) noexcept {
    put(record_prefix, 0, kVideoFrameMagic, 4);
    put(record_prefix, 4, header.profile ? 2 : kVideoProtocolVersion, 2);
    put(record_prefix, 6, kFrameHeaderBytes, 2);
    put(record_prefix, 8, (header.presentation_budget_ns << 1) | (header.idr ? 1U : 0U), 4);
    put(record_prefix, 12, header.frame, 8);
    put(record_prefix, 20, header.index, 4);
    put(record_prefix, 24, header.count, 4);
    put(record_prefix, 28, header.sequence, 8);
    put(record_prefix, 36, header.timestamp_ns, 8);
    put(record_prefix, 44, header.frame_bytes, 4);
    put(record_prefix, 48, header.payload_bytes, 4);
    std::uint32_t metadata = 0;
    if (header.profile) {
        const auto& p = *header.profile;
        const unsigned resolution = protocol::video_resolution_index(p.width, p.height);
        metadata = (resolution << 16) | (static_cast<unsigned>(p.fps) << 8) | static_cast<unsigned>(p.codec);
    }
    put(record_prefix, 52, metadata, 4);
}

core::Result<VideoFrameHeader>
decode_frame_header(std::span<const std::uint8_t> record,
                    const NegotiatedLimits& limits) noexcept {
    if (record.size() < kFrameHeaderBytes) {
        return malformed();
    }
    if (record.size() > kFrameHeaderBytes + kMaxDatagramPayload) {
        return oversize();
    }
    if (get<4>(record, 0) != kVideoFrameMagic || get<2>(record, 6) != kFrameHeaderBytes ||
        (get<2>(record, 4) == 1 && get<4>(record, 52) != 0)) {
        return malformed();
    }
    if (get<2>(record, 4) != kVideoProtocolVersion && get<2>(record, 4) != 2) {
        return Error{ErrorCode::protocol_version_mismatch};
    }
    VideoFrameHeader header{};
    if (get<2>(record, 4) == 2) {
        const auto bits = get<4>(record, 52);
        const auto resolution = bits >> 16;
        const auto fps = (bits >> 8) & 255;
        const auto codec = bits & 255;
        if (resolution < 1 || resolution > 9 || (fps != 30 && fps != 60) || (codec != 3 && codec != 5 && codec != 6 && codec != 7)) { return malformed(); }
        header.profile = protocol::VideoProfile{protocol::kVideoResolutions[resolution-1].width, protocol::kVideoResolutions[resolution-1].height, static_cast<std::uint8_t>(fps), static_cast<protocol::VideoCodec>(codec)};
    }
    header.frame = get<8>(record, 12);
    header.index = static_cast<std::uint32_t>(get<4>(record, 20));
    header.count = static_cast<std::uint32_t>(get<4>(record, 24));
    header.sequence = get<8>(record, 28);
    header.timestamp_ns = get<8>(record, 36);
    header.frame_bytes = static_cast<std::uint32_t>(get<4>(record, 44));
    header.payload_bytes = static_cast<std::uint32_t>(get<4>(record, 48));
    header.idr = (get<4>(record, 8) & 1U) != 0;
    header.presentation_budget_ns = static_cast<std::uint32_t>(get<4>(record, 8) >> 1);
    if (header.presentation_budget_ns && (!limits.presentation_deadlines || header.index + 1 != header.count)) {
        return malformed();
    }

    const auto datagram_cap = std::min<std::size_t>(limits.max_datagram_payload, kMaxDatagramPayload);
    const auto unit_cap = std::min<std::size_t>(limits.max_access_unit_bytes, kMaxAccessUnitBytes);
    if (header.frame_bytes == 0) {
        return malformed();
    }
    if (header.frame_bytes > unit_cap) {
        return oversize();
    }
    if (header.payload_bytes == 0) {
        return malformed();
    }
    if (header.payload_bytes > datagram_cap) {
        return oversize();
    }
    if (record.size() != kFrameHeaderBytes + header.payload_bytes) {
        return malformed();
    }
    const auto expected_count =
        static_cast<std::uint32_t>((header.frame_bytes + datagram_cap - 1) / datagram_cap);
    if (header.count != expected_count || header.index >= header.count) {
        return malformed();
    }
    const std::size_t offset = static_cast<std::size_t>(header.index) * datagram_cap;
    const auto expected_payload = static_cast<std::uint32_t>(
        std::min<std::size_t>(datagram_cap, header.frame_bytes - offset));
    if (header.payload_bytes != expected_payload) {
        return malformed();
    }
    return header;
}

static constexpr std::uint32_t kDeadlineOffer = 0x44504c31U; // DPL1

void encode_limits_record(std::array<std::uint8_t, kLimitsRecordBytes>& record,
                          const NegotiatedLimits& limits) noexcept {
    std::span<std::uint8_t> out{record};
    put(out, 0, kVideoLimitsMagic, 4);
    put(out, 4, kVideoProtocolVersion, 2);
    put(out, 6, kLimitsRecordBytes, 2);
    put(out, 8, kLimitsRecordKind, 4);
    put(out, 12, limits.max_datagram_payload, 4);
    put(out, 16, limits.max_access_unit_bytes, 4);
    put(out, 20, limits.socket_budget_bytes, 4);
    put(out, 24, limits.presentation_deadlines ? kDeadlineOffer : 0, 4);
    put(out, 28, 0, 4);
}

core::Result<NegotiatedLimits>
decode_limits_record(std::span<const std::uint8_t> record) noexcept {
    if (record.size() != kLimitsRecordBytes) {
        return malformed();
    }
    if (get<4>(record, 0) != kVideoLimitsMagic || get<2>(record, 6) != kLimitsRecordBytes ||
        get<4>(record, 8) != kLimitsRecordKind || get<4>(record, 28) != 0) {
        return malformed();
    }
    if (get<2>(record, 4) != kVideoProtocolVersion) {
        return Error{ErrorCode::protocol_version_mismatch};
    }
    NegotiatedLimits limits{};
    limits.max_datagram_payload = static_cast<std::uint32_t>(get<4>(record, 12));
    limits.max_access_unit_bytes = static_cast<std::uint32_t>(get<4>(record, 16));
    limits.socket_budget_bytes = static_cast<std::uint32_t>(get<4>(record, 20));
    limits.presentation_deadlines = get<4>(record, 24) == kDeadlineOffer;
    if (get<4>(record, 24) != 0 && !limits.presentation_deadlines) {
        return malformed();
    }
    if (limits.max_datagram_payload < kMinDatagramPayload ||
        limits.max_datagram_payload > kMaxDatagramPayload ||
        limits.max_access_unit_bytes == 0 || limits.max_access_unit_bytes > kMaxAccessUnitBytes ||
        limits.socket_budget_bytes == 0 ||
        limits.socket_budget_bytes > static_cast<std::uint32_t>(kSocketBudgetBytes)) {
        return Error{ErrorCode::protocol_negotiation_failed};
    }
    return limits;
}

core::Result<NegotiatedLimits>
negotiate_limits(const NegotiatedLimits& local, const NegotiatedLimits& peer) noexcept {
    NegotiatedLimits agreed{};
    agreed.max_datagram_payload = std::min(local.max_datagram_payload, peer.max_datagram_payload);
    agreed.max_access_unit_bytes = std::min(local.max_access_unit_bytes, peer.max_access_unit_bytes);
    agreed.socket_budget_bytes = std::min(local.socket_budget_bytes, peer.socket_budget_bytes);
    if (agreed.max_datagram_payload < kMinDatagramPayload || agreed.max_access_unit_bytes == 0 ||
        agreed.socket_budget_bytes == 0) {
        return Error{ErrorCode::protocol_negotiation_failed};
    }
    return agreed;
}

core::Result<PeerCredentials> authorize_peer(const PeerCredentials& peer,
                                             std::uint32_t expected_uid) noexcept {
    if (peer.uid != expected_uid) {
        return Error{ErrorCode::transport_unauthorized_peer};
    }
    return peer;
}

std::uint32_t recommended_socket_buffer_bytes(const protocol::VideoProfile& profile) noexcept {
    // ~250 ms burst headroom at a conservative 0.5 bpp rate:
    // (width * height * fps * 0.5 / 8) * 0.25 = (pixels_per_sec / 64).
    const auto pixels_per_sec = static_cast<std::uint64_t>(profile.width) *
                                static_cast<std::uint64_t>(profile.height) *
                                static_cast<std::uint64_t>(profile.fps);
    const auto target = pixels_per_sec / 64ULL;
    const auto clamped = std::clamp<std::uint64_t>(target, kMinSocketBufferBytes, kMaxSocketBufferBytes);
    return static_cast<std::uint32_t>(clamped);
}

VideoBackpressureBudget
recommended_backpressure_budget(const std::optional<protocol::VideoProfile>& profile) noexcept {
    // Transient backpressure hold bounds (#144, #85 PR 3):
    // - Age: ~2 frame intervals (ceil(2000 / fps) ms), clamped to [50 ms, 100 ms]
    //   (50 ms at 60 fps, 67 ms at 30 fps). Owner-approved hold window; unchanged.
    // - Bytes (multi-AU queue policy, scaled by frame pixel count independent of
    //   fps and orientation):
    //     * unknown / <= 480p (384,000 px):   256 KiB (262,144 B)
    //     * <= 720p           (921,600 px):   512 KiB (524,288 B)
    //     * <= 1080p        (2,073,600 px): 1,024 KiB (1,048,576 B; margin over 728 KiB fixture)
    //     * <= 1440p        (3,686,400 px): 1,536 KiB (1,572,864 B; margin over 863 KiB fixture)
    //     * > 1440p (4K)    (8,294,400 px): 2,048 KiB (2,097,152 B)
    //   Together with VideoOutlet's empty-queue single-AU admission (up to
    //   negotiated max_access_unit_bytes <= kMaxAccessUnitBytes), pending AU
    //   payload bytes stay bounded at <= max(tier, negotiated AU cap) <= 4 MiB.
    const std::uint32_t fps = (profile && profile->fps > 0) ? profile->fps : 30U;
    const std::uint32_t two_frames_ms = (2000U + fps - 1U) / fps;
    const auto max_age = std::chrono::milliseconds{std::clamp<std::uint32_t>(two_frames_ms, 50U, 100U)};
    std::size_t max_bytes = kMinSocketBufferBytes;
    if (profile && profile->width > 0 && profile->height > 0 && profile->fps > 0) {
        const auto pixels = static_cast<std::uint64_t>(profile->width) *
                            static_cast<std::uint64_t>(profile->height);
        constexpr std::uint64_t k480pPixels = 800ULL * 480ULL;
        constexpr std::uint64_t k720pPixels = 1280ULL * 720ULL;
        constexpr std::uint64_t k1080pPixels = 1920ULL * 1080ULL;
        constexpr std::uint64_t k1440pPixels = 2560ULL * 1440ULL;
        constexpr std::size_t kKiB = 1024U;
        if (pixels <= k480pPixels) {
            max_bytes = 256U * kKiB;
        } else if (pixels <= k720pPixels) {
            max_bytes = 512U * kKiB;
        } else if (pixels <= k1080pPixels) {
            max_bytes = 1024U * kKiB;
        } else if (pixels <= k1440pPixels) {
            max_bytes = 1536U * kKiB;
        } else {
            max_bytes = 2048U * kKiB;
        }
    }
    return {max_bytes, max_age};
}

} // namespace aa::ipc
