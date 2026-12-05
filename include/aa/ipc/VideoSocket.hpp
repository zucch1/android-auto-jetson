// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/core/Result.hpp>
#include <aa/core/Time.hpp>
#include <aa/protocol/Protocol.hpp>
#include <optional>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace aa::ipc {

// AF_UNIX SOCK_SEQPACKET encoded-H.264 channel. This is the wire contract
// proven by the task-10 benchmark spike (tools/aa-ipc-bench) and implemented
// as the production socket in task 22; both share these exact limits and the
// fixed header layout below. The task-10 framing stays the wire authority:
// data records are byte-identical to the spike at the default limits.
//
// Ownership/threading: the producer (receiver media path) writes access units,
// the consumer (decode helper) reassembles them. One socket per consumer;
// queues are bounded and a slow consumer loses data at access-unit granularity
// with drop-to-IDR resync, never unbounded memory. The channel itself is
// caller-driven and thread-free: send on one thread, receive on another, no
// internal threads exist to leak on disconnect.
//
// Error contract: malformed headers, inconsistent fragments, zero-length
// records and oversize records are rejected (transport_malformed_frame /
// transport_oversize_frame) and drive loss/resync. End of stream is the
// producer shutting down its write side, never a zero-length record.
inline constexpr std::size_t kMinDatagramPayload = 1024;
inline constexpr std::size_t kMaxDatagramPayload = 16UL * 1024;
inline constexpr std::size_t kMaxAccessUnitBytes = 4UL * 1024 * 1024;
inline constexpr std::size_t kFrameHeaderBytes = 56;
inline constexpr int kSocketBudgetBytes = 256 * 1024;
inline constexpr std::uint32_t kMinSocketBufferBytes = 256U * 1024U;
inline constexpr std::uint32_t kMaxSocketBufferBytes = 4U * 1024U * 1024U;

struct SocketBufferResult final {
    std::uint32_t requested_bytes{};
    // Authoritative raw `getsockopt()` kernel option value (Linux typically
    // returns `2 * clamped`, subject to `SOCK_MIN_SNDBUF`/`SOCK_MIN_RCVBUF`
    // floors and `net.core.wmem_max`/`rmem_max` ceilings).
    std::uint32_t granted_raw_bytes{};
    // Normalized Linux option value (`granted_raw_bytes / 2`) for comparison
    // with `requested_bytes`; only reflects the applied grant when
    // `setsockopt_errno == 0 && getsockopt_errno == 0` (`granted_raw_bytes` and
    // the errno fields remain authoritative, not a guaranteed capacity).
    std::uint32_t granted_bytes{};
    int setsockopt_errno{0};
    int getsockopt_errno{0};

    [[nodiscard]] constexpr bool short_grant() const noexcept {
        return setsockopt_errno == 0 && getsockopt_errno == 0 && granted_bytes < requested_bytes;
    }
    [[nodiscard]] constexpr bool has_warning() const noexcept {
        return setsockopt_errno != 0 || getsockopt_errno != 0 || short_grant();
    }

    [[nodiscard]] friend constexpr bool operator==(const SocketBufferResult&,
                                                   const SocketBufferResult&) noexcept = default;
};

// Protocol version carried in every record (task-10 layout, header offset 4).
// A record with a different version is rejected protocol_version_mismatch.
inline constexpr std::uint16_t kVideoProtocolVersion = 1;

// Record magics (big-endian u32 at offset 0). Data records use the task-10
// frame magic; the negotiated-limits exchange uses its own record kind so the
// data-plane framing never changes shape.
inline constexpr std::uint32_t kVideoFrameMagic = 0x41415631U; // "AAV1"
inline constexpr std::uint32_t kVideoLimitsMagic = 0x41414C31U; // "AAL1"

// Fixed 56-byte wire header (field order is the wire layout).
struct VideoFrameHeader final {
    std::uint64_t frame{};         // access-unit id
    std::uint64_t sequence{};      // per-fragment sequence
    std::uint64_t timestamp_ns{};  // monotonic, common A/V clock
    std::uint32_t index{};         // fragment index
    std::uint32_t count{};         // fragment count
    std::uint32_t frame_bytes{};   // full access-unit size
    std::uint32_t payload_bytes{}; // bytes in this fragment
    bool idr{};                    // access unit is an IDR
    std::optional<protocol::VideoProfile> profile{};
};

// Peer credential gate: only the registered consumer (UID check via
// SO_PEERCRED) may connect; unauthorized peers are rejected and counted.
struct PeerCredentials final {
    std::uint32_t uid{};
    std::uint32_t pid{};
};

// Negotiated channel limits. Each side offers its bounds in the limits record;
// the effective limits are the per-field minimum, which is always within the
// hard wire caps above. offer -> negotiate -> both sides stream with the same
// effective values. Queue model (proven by the task-10 budgets): the bounded
// queues are the kernel socket buffers (SO_SNDBUF/SO_RCVBUF capped at
// socket_budget_bytes) plus one bounded reassembly slot; there is no
// unbounded userspace buffering anywhere.
// The most later access units a consumer may say its decoder needs queued
// before it returns a picture (docs/gpu-video.md, "Measured limitation").
inline constexpr std::uint32_t kMaxDecoderHoldUnits = 1;

struct NegotiatedLimits final {
    std::uint32_t max_datagram_payload{kMaxDatagramPayload};
    std::uint32_t max_access_unit_bytes{kMaxAccessUnitBytes};
    std::uint32_t socket_budget_bytes{kSocketBudgetBytes};
    // 0 (the default): the consumer's decoder returns a picture on its own.
    // 1: only once the next access unit is queued, so a producer that holds
    // video releases each unit that much earlier.
    std::uint32_t decoder_hold_units{0};

    [[nodiscard]] friend constexpr bool operator==(const NegotiatedLimits&,
                                                   const NegotiatedLimits&) noexcept = default;
};

[[nodiscard]] constexpr bool valid_negotiated_limits(const NegotiatedLimits& limits) noexcept {
    return limits.max_datagram_payload >= kMinDatagramPayload &&
           limits.max_datagram_payload <= kMaxDatagramPayload &&
           limits.max_access_unit_bytes > 0 &&
           limits.max_access_unit_bytes <= kMaxAccessUnitBytes &&
           limits.socket_budget_bytes > 0 &&
           limits.socket_budget_bytes <= static_cast<std::uint32_t>(kSocketBudgetBytes) &&
           limits.decoder_hold_units <= kMaxDecoderHoldUnits;
}

// Limits-exchange record: fixed 32-byte big-endian record sent by each side
// immediately after the peer-credential gate passes, before any data record.
//   offset  0: magic (kVideoLimitsMagic)
//   offset  4: protocol version (u16), record size (u16 = 32)
//   offset  8: kind (u32 = 1)
//   offset 12: max_datagram_payload (u32)
//   offset 16: max_access_unit_bytes (u32)
//   offset 20: socket_budget_bytes (u32)
//   offset 24: decoder_hold_units (u32, 0..kMaxDecoderHoldUnits)
//   offset 28: reserved (u32 = 0)
inline constexpr std::size_t kLimitsRecordBytes = 32;
inline constexpr std::uint32_t kLimitsRecordKind = 1;

// One reassembled encoded access unit. `sequence` is the wire sequence of the
// first fragment; `payload` holds exactly `frame_bytes` encoded bytes.
struct VideoAccessUnit final {
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};
    bool idr{};
    std::vector<std::uint8_t> payload{};
    std::optional<protocol::VideoProfile> profile{};

    [[nodiscard]] friend bool operator==(const VideoAccessUnit&,
                                         const VideoAccessUnit&) noexcept = default;
};

// Producer-side request handed to the channel; the channel owns fragmentation.
struct VideoSendRequest final {
    std::uint64_t frame{};
    std::uint64_t timestamp_ns{};
    bool idr{};
    std::span<const std::uint8_t> payload{};
    std::optional<protocol::VideoProfile> profile{};
};

// Pure wire codec (no sockets). Every decode failure is a typed error; no
// path allocates beyond the caller-supplied spans.
void encode_frame_header(std::span<std::uint8_t> record_prefix,
                         const VideoFrameHeader& header) noexcept;
[[nodiscard]] core::Result<VideoFrameHeader>
decode_frame_header(std::span<const std::uint8_t> record, const NegotiatedLimits& limits) noexcept;

void encode_limits_record(std::array<std::uint8_t, kLimitsRecordBytes>& record,
                          const NegotiatedLimits& limits) noexcept;
[[nodiscard]] core::Result<NegotiatedLimits>
decode_limits_record(std::span<const std::uint8_t> record) noexcept;

// Effective limits = per-field minimum of both offers (already hard-bounded by
// decode), except decoder_hold_units, a consumer's requirement: the maximum. Documented in docs/video/video-socket.md.
[[nodiscard]] core::Result<NegotiatedLimits>
negotiate_limits(const NegotiatedLimits& local, const NegotiatedLimits& peer) noexcept;

// SO_PEERCRED policy: the peer must run as the expected UID (production passes
// the process UID = same-UID only). Fails closed with
// transport_unauthorized_peer on any mismatch.
[[nodiscard]] core::Result<PeerCredentials>
authorize_peer(const PeerCredentials& peer, std::uint32_t expected_uid) noexcept;

// Bounded producer-side tolerance for transient EAGAIN backpressure (#144).
// Prevents a single brief socket-full window immediately after a large AU
// from throwing the stream into waiting_idr while keeping both memory and
// queueing latency strictly bounded.
struct VideoBackpressureBudget final {
    std::size_t max_bytes{};
    std::chrono::milliseconds max_age{};

    [[nodiscard]] friend constexpr bool operator==(const VideoBackpressureBudget&,
                                                   const VideoBackpressureBudget&) noexcept = default;
};

[[nodiscard]] std::uint32_t
recommended_socket_buffer_bytes(const protocol::VideoProfile& profile) noexcept;

[[nodiscard]] VideoBackpressureBudget
recommended_backpressure_budget(const std::optional<protocol::VideoProfile>& profile) noexcept;

} // namespace aa::ipc
