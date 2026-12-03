// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/gpu/FrameLease.hpp>
#include <aa/consumer/gpu/LayoutAllowlist.hpp>
#include <aa/consumer/gpu/VideoPath.hpp>
#include <aa/protocol/Protocol.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace aa::consumer::gpu {

// The first real random-access AU of a stream, held by the worker (not
// submitted) until step 5 of §8 "Opening a qualified-layout handle".
struct HeldAu final {
    std::uint64_t frame{};
    bool random_access{};
    bool self_configuring{}; // carries every header it references
    protocol::VideoCodec codec{protocol::VideoCodec::h264};
    std::uint8_t bit_depth{8};
    std::uint32_t coded_width{};
    std::uint32_t coded_height{};
    std::size_t bytes{};
};

// The identity of one indexed CAPTURE allocation (fstat inode, lseek size).
struct BufferIdentity final {
    std::uint64_t inode{};
    std::uint64_t size{};

    [[nodiscard]] friend bool operator==(const BufferIdentity&, const BufferIdentity&) = default;
};
using PoolIdentities = std::map<std::uint32_t, BufferIdentity>; // by buffer index

// One CAPTURE dequeue as the backend saw it. `identity` is the dequeued
// buffer's observed allocation identity; drain and publication require it to
// match the identity recorded at that index exactly (inode AND size).
struct CaptureEvent final {
    std::uint32_t buffer_index{};
    BufferIdentity identity{};
    std::uint32_t bytesused{};
    bool last{};  // V4L2_BUF_FLAG_LAST
    bool error{}; // V4L2_BUF_FLAG_ERROR
    std::optional<std::uint64_t> matched_input{}; // AU id the output maps to, if any
};

// Who may open with a layout. Only the qualification harness may use a
// provisional (not owner-approved) allowlist entry.
enum class OpenAdmission : std::uint8_t { production, qualification_harness };

enum class OpenStep : std::uint8_t {
    waiting_for_entry,   // no held AU yet
    held,                // step 0: held AU recorded, known IDR not yet submitted
    known_idr_submitted, // step 1: waiting for the one allowed SOURCE_CHANGE and the pool
    pool_recorded,       // step 1 done: buffer identities recorded
    draining,            // step 2: STOP issued
    drained,             // step 2: LAST seen and every pre-STOP OUTPUT buffer back
    known_frame_checked, // step 2: pixels checked through the real import path
    known_frame_retired, // step 3: its retirement completed
    restarted,           // step 3: STREAMOFF/STREAMON without REQBUFS
    armed,               // step 5: held AU submitted; publication allowed
    refused,
};

// §8 steps 1-5 as an explicit state machine, one per decoder handle and
// capture generation. The worker drives the real V4L2 calls and reports what
// happened; this class decides what is allowed. Its validation result belongs
// to this handle's pool only: a new handle, REQBUFS or pool starts a new
// instance and inherits nothing. Every refusal is `layout_unqualified` with
// a cause: `not_entry_point`, `sequence_violation`, `source_change_after_known_idr`,
// `pool_replaced`, `pool_check:<what>`, `unrecorded_buffer`,
// `entry_not_approved`, `known_frame_decode_error`, `unexpected_picture`, `known_frame_missing`,
// `known_frame_mismatch`, `pool_reallocated`, `pool_identity_changed`,
// `header_transition`, `validation_timeout`.
class QualifiedOpen final {
public:
    QualifiedOpen(std::uint64_t capture_generation, Clock::time_point opened_at,
                  std::chrono::milliseconds deadline = std::chrono::milliseconds{1000},
                  OpenAdmission admission = OpenAdmission::production);

    // Step 0. Only a random-access, self-configuring AU is an entry point.
    std::optional<Refusal> hold(const HeldAu& au);
    // Step 1. `known_au_id` is the reserved identity of the built-in known
    // IDR: its picture never reaches the mailbox, pacing, telemetry, startup
    // credit or a callback.
    std::optional<Refusal> known_idr_submitted(std::uint64_t known_au_id);
    std::optional<Refusal> source_change();
    // Records each index's identity. In production a pool derived from a
    // provisional entry is refused (`entry_not_approved`).
    std::optional<Refusal> pool_allocated(const PoolCheck& check);
    // Step 2.
    std::optional<Refusal> stop_issued(std::uint32_t pre_stop_output_buffers);
    std::optional<Refusal> output_returned();
    std::optional<Refusal> capture_dequeued(const CaptureEvent& event);
    std::optional<Refusal> finish_drain();
    std::optional<Refusal> known_frame_checked(bool pixels_ok);
    // Step 3.
    std::optional<Refusal> known_frame_retired();
    // `identities`: observed again per index after the restart.
    std::optional<Refusal> restarted(bool reqbufs_issued, const PoolIdentities& identities);
    // Steps 4-5. `headers_replace_known`: the held AU carries every active
    // header itself, so the known IDR's parameter sets are replaced.
    std::optional<Refusal> submit_held(bool headers_replace_known, Clock::time_point now);

    // Only error-free output that matches a real input and whose buffer is the
    // recorded allocation at its index, after step 5.
    [[nodiscard]] bool may_publish(const CaptureEvent& event);

    // The 1 s deadline from open to step 5 (validation_timeout).
    std::optional<Refusal> tick(Clock::time_point now);

    [[nodiscard]] OpenStep step() const noexcept { return step_; }
    [[nodiscard]] const std::optional<Refusal>& refusal() const noexcept { return refusal_; }
    [[nodiscard]] std::uint64_t capture_generation() const noexcept { return capture_generation_; }
    [[nodiscard]] const std::optional<HeldAu>& held() const noexcept { return held_; }
    [[nodiscard]] std::optional<std::uint64_t> known_frame_inode() const noexcept { return known_frame_inode_; }

private:
    std::optional<Refusal> refuse(std::string cause);
    std::optional<Refusal> expect(OpenStep expected);
    [[nodiscard]] bool recorded(const CaptureEvent& event) const;

    std::uint64_t capture_generation_;
    Clock::time_point opened_at_;
    std::chrono::milliseconds deadline_;
    OpenAdmission admission_;
    OpenStep step_{OpenStep::waiting_for_entry};
    std::optional<Refusal> refusal_{};
    std::optional<HeldAu> held_{};
    std::uint64_t known_au_id_{};
    unsigned source_changes_{};
    PoolIdentities identities_{};
    std::uint32_t pending_output_{};
    bool last_seen_{};
    std::optional<std::uint64_t> known_frame_inode_{};
    bool published_any_{};
};

} // namespace aa::consumer::gpu
