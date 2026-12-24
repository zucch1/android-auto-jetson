// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <aa/consumer/DecodeTelemetry.hpp>
#include <aa/consumer/UploadFrame.hpp>
#include <aa/core/Result.hpp>
#include <aa/core/Time.hpp>
#include <aa/ipc/VideoSocket.hpp>
#include <aa/protocol/Protocol.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace aa::consumer {

namespace gpu {
struct ZeroCopyPicture; // aa/consumer/gpu/ZeroCopyPicture.hpp
}

// Consumer-side GStreamer video decode helper (libaareceiver-consumer). It
// consumes reassembled encoded access units as delivered by the task-22 video
// channel (aa::ipc::VideoAccessUnit) and hands decoded frames back through a
// caller-supplied callback, carrying the channel's monotonic A/V correlation
// metadata (frame id, wire sequence, timestamp_ns) through to every output.
//
// Task-9 reduced scope (owner-signed 2026-10-06,
// .omo/evidence/jetson-android-auto-receiver/task-9-owner-signoff.json): the
// decode p95 latency budget (<=33 ms at 1280x720@30) and the SOFTWARE H.264
// FALLBACK qualification are WITHDRAWN claims. This helper, its tests and its
// evidence record measured budgets but never claim them as met.
//
// Ownership/threading: by default the caller drives the backend directly.
// With DecodeExecution::worker a dedicated thread drives the backend. In both
// cases one caller at a time drives the helper and callbacks run on the pump()
// caller's thread. In worker mode close() may also race a live call; join the
// calling thread before moving or destroying the helper.
//
// Backend honesty (mirrors tools/aa-decode-probe): the NVIDIA path is
// runtime-detected and preferred when its COMPLETE output path is usable.
// There is no compile-time assumption that JetPack implies the plugins. An
// NVMM-only decoder (nvv4l2decoder) is usable only together with the
// runtime-detected NVMM conversion (nvvidconv); if that conversion or the
// pipeline construction is unavailable, the NVIDIA candidate is explicitly
// disabled with a recorded cause in the DecodeReport and automatic mode falls
// back to the software backend. Explicit DecodeBackend::nvidia requests never
// silently downgrade: they fail typed instead. This helper's pipeline is NOT
// the todo-9 probe pipeline and inherits none of its qualification: the
// NVIDIA path's qualification claim stays limited to what the todo-9 probe
// certified.
//
// Caps negotiation accepts every resolution/rate/codec defined by the protocol.
// Runtime element discovery decides codec availability. Observed output
// dimensions must match the selected profile; no throughput limit is imposed.

#ifdef AA_DECODE_HELPER_TEST_CLOCK
struct DecodeWorkerTestHooks;
#endif

// Decoder backend selection policy for open().
enum class DecodeBackend {
    automatic, // NVIDIA when viable, otherwise software
    software,  // host software decoder for the selected codec
    nvidia,    // NVIDIA (nvv4l2decoder) only; typed error when not viable
};

// One known decoder element and its runtime detection result (the probe's
// honesty pattern: presence and viability are measured, never assumed).
// `viable` means a COMPLETE usable output path, not just a READY transition:
// NVMM-only decoders (nvv4l2decoder emits only video/x-raw(memory:NVMM), per
// the task-9 element inspection) additionally require the runtime-detected
// NVMM conversion element before they count as viable. apply_output_path_policy
// folds that rule in and records the disable cause here when the path is
// incomplete.
struct BackendCandidate final {
    std::string element;   // GStreamer element name (e.g. "nvv4l2decoder")
    bool hardware{};       // NVIDIA-class element per the probe's known table
    bool requires_nvmm_conversion{}; // NVMM-only decoder output
    bool available{};      // factory present in the GStreamer registry
    bool viable{};         // complete usable path (decoder READY + conversion)
    std::string cause;     // recorded note/cause for availability and viability
};

// What the hardware decoder was told about its decoded picture buffer
// (nvv4l2decoder `disable-dpb`, #493). The buffer can hold a picture back until
// later ones arrive, so it is switched off when the stream's own parameter sets
// prove that no picture is reordered and at most one is referenced (the
// zero-copy path's rule, docs/gpu-video.md §8), and kept on any doubt.
enum class DecoderDpb : std::uint8_t {
    not_applicable, // software decoder, other codec, or nothing submitted yet
    kept,
    disabled,
    no_control, // a hardware decoder without the property: its default stays
};

[[nodiscard]] constexpr std::string_view to_string(DecoderDpb dpb) noexcept {
    switch (dpb) {
    case DecoderDpb::kept: return "kept";
    case DecoderDpb::disabled: return "disabled";
    case DecoderDpb::no_control: return "no_control";
    case DecoderDpb::not_applicable: break;
    }
    return "not_applicable";
}

// Runtime decode report: full detection table plus selection and recorded
// enable/disable causes. Counters grow across submit/pump calls. On
// probe_backends() (no session open) nvidia_enabled/nvidia_cause report NVIDIA
// viability; after open() they describe the selection actually made.
struct DecodeReport final {
    std::vector<BackendCandidate> backends{};
    bool nvmm_conversion_available{};  // nvvidconv runtime-detected and READY-viable
    std::string nvmm_conversion_cause{}; // recorded detection note for the conversion
    DecodeBackend requested{DecodeBackend::automatic};
    std::string selected_element{};
    bool nvidia_enabled{};
    std::string nvidia_cause{};      // recorded cause for enable or disable
    std::string negotiated_caps{};   // observed output caps (set on first frame)
    std::uint64_t frames_delivered{};
    std::uint64_t frames_unmatched{}; // outputs whose PTS matched no submitted AU
    // Accepted AUs lost on invalidation, counted once (late unmatched samples
    // do not count again). Cumulative for this open session, including EOS.
    std::uint64_t frames_lost_retention{};
    std::uint64_t frames_lost_capacity{};
    std::uint64_t frames_lost_eos{};
    // Accepted AUs still undelivered at close(): teardown or a mid-stream
    // decoder replacement. Counted only; close() cannot fail a pump. While
    // worker_fault is restart_required the owner is still live and all loss
    // counters are lower bounds.
    std::uint64_t frames_lost_close{};
    // Non-IDR AUs discarded by submit() (ipc_consumer_rejected) while
    // awaiting a recovery IDR. Never accepted, so not "lost", but counted so
    // the recovery gap stays visible after the one-shot loss notice.
    std::uint64_t frames_discarded_awaiting_idr{};
    bool awaiting_idr{}; // current recovery state; an accepted IDR clears it
    bool software_path_available{true};
    std::string software_path_cause{};
    std::optional<protocol::VideoCodec> codec{};
    // Worker watchdog/teardown fault, readable after close().
    std::optional<ErrorCode> worker_fault{};
    // The session opens its device after open() returned (zero copy), so a
    // worker_fault before the first shown picture is a failed open (#487).
    bool deferred_open{};
    DecodeExecution execution{DecodeExecution::synchronous};
    DecoderDpb decoder_dpb{DecoderDpb::not_applicable};
    // Present only for GPU upload. Immutable snapshots survive worker handoff.
    std::shared_ptr<const std::string> upload_error_detail{};
    std::shared_ptr<const DecodeColourDisagreement> upload_colour_disagreement{};
};

// Pure output-path policy (no GStreamer calls): a READY-viable NVMM-only
// decoder is usable only when the NVMM conversion is available. Otherwise the
// candidate is disabled and its cause records the missing conversion. Exposed
// so tests can pin the rule even where the environment cannot (Jetson elements
// on a non-Jetson host).
void apply_output_path_policy(BackendCandidate& candidate, bool nvmm_conversion_available);

// Pure selection result over a probed table (no GStreamer calls).
struct BackendSelection final {
    std::string element{};   // empty when usable == false
    bool hardware{};
    bool nvidia_enabled{};
    std::string nvidia_cause{};
    bool usable{true};       // false: the request cannot be satisfied (typed error)
};

// Pure selection policy (no GStreamer calls): first viable hardware candidate
// for automatic/nvidia, first viable software candidate for automatic/software.
// usable == false when the request has no viable candidate; open() maps that to
// channel_decode_unavailable (explicit NVIDIA requests never silently downgrade).
[[nodiscard]] BackendSelection select_backend(const DecodeReport& report, DecodeBackend request);

// Decoded I420 frame with the channel's monotonic correlation metadata carried
// through unchanged from the submitted access unit. i420 is tightly packed:
// Y (width*height) + U (width*height/4) + V (width*height/4).
struct DecodedFrame final {
    std::uint64_t frame{};         // channel access-unit id
    std::uint64_t sequence{};      // wire sequence of the AU's first fragment
    std::uint64_t timestamp_ns{};  // monotonic A/V correlation timestamp
    std::uint16_t width{};
    std::uint16_t height{};
    std::vector<std::uint8_t> i420{};
    std::uint8_t fps{30};
    std::shared_ptr<const UploadFrame> upload{};
    // The zero-copy path (docs/gpu-video.md §2): a leased decoder allocation
    // instead of pixels; i420 and upload stay empty.
    std::shared_ptr<const gpu::ZeroCopyPicture> gpu{};
};

using FrameCallback = std::function<void(const DecodedFrame&)>;

struct DecodeConfig final {
    protocol::VideoProfile caps{};   // must satisfy protocol::valid_video_profile
    DecodeBackend backend{DecodeBackend::automatic};
    FrameCallback on_frame{};
    // Observed submit-entry through matched I420 copy completion, before the
    // frame callback. Unmatched/expired outputs never acquire a duration.
    // Diagnostic stages distinguish successful push return, sink-pad
    // observed arrival (not decoder completion/CPU), pull return and map/copy
    // start. Arrival is optional (bounded 512 entries / 5s, ambiguous PTS lost).
    DecodeCompletionObserver on_completion{};
    DecodeExecution execution{DecodeExecution::synchronous};
    // Opt in to stride-preserving, 8-bit NVIDIA output in DecodedFrame::upload.
    bool gpu_upload{};
};

// Automatic backend selection and functional software substitution occur
// only during open(). Pipeline failures observed AFTER open() are terminal for
// that helper: runtime decoder errors return channel_decode_failed (observed
// dimension mismatch returns channel_caps_unsupported), with no automatic
// restart or backend switch. The caller must close and reopen externally,
// then supply a decodable IDR with the necessary parameter sets. An
// asynchronous startup error first observed later is terminal under the same
// contract. No runtime recovery guarantee, decode-latency budget claim, or
// software-fallback qualification is made.
class DecodeHelper final {
public:
    // Runtime decoder detection over the probe's known candidate table
    // (nvv4l2decoder, openh264dec, avdec_h264, nvh264dec): no pipeline is
    // built, nothing is selected. Always safe to call before open().
    [[nodiscard]] static DecodeReport probe_backends(protocol::VideoCodec codec = protocol::VideoCodec::h264);

    // Caps negotiation + backend selection + pipeline construction.
    // channel_caps_unsupported: caps outside the channel budget profile.
    // channel_decode_unavailable: no viable decoder backend for `config.backend`.
    // channel_decode_failed: the GStreamer pipeline could not be started.
    // Worker mode: channel_decode_timeout when the cold-start deadline expires,
    // channel_decode_quarantined while an earlier owner is winding down, or
    // restart_required while an earlier teardown has exceeded its deadline.
    [[nodiscard]] static core::Result<DecodeHelper> open(DecodeConfig config);

    ~DecodeHelper();

    DecodeHelper(const DecodeHelper&) = delete;
    DecodeHelper& operator=(const DecodeHelper&) = delete;
    DecodeHelper(DecodeHelper&& other) noexcept;
    DecodeHelper& operator=(DecodeHelper&& other) noexcept;

    // Feed one encoded access unit (task-22 framing metadata). The unit's
    // timestamp_ns becomes the buffer PTS and must carry valid, strictly
    // increasing, session-unique timestamps; no timestamp reset at IDR
    // recovery (each open() is a fresh session, so its first timestamp may be
    // zero, but GST_CLOCK_TIME_NONE is never valid and a timestamp is never
    // reused - not even after its correlation was delivered or invalidated).
    //
    // Refusal contract:
    //  - ipc_queue_full is the BYTE-REJECTION and is RETRYABLE: the feed
    //    backlog cannot take this AU (payload larger than the whole backlog,
    //    or remaining capacity smaller than the payload - the incoming AU
    //    counts against the limit and exactly filling it is accepted). The AU
    //    acquires no correlation mapping and does not consume its timestamp,
    //    so the SAME timestamp can be resubmitted after the backlog drains.
    //  - ipc_consumer_rejected is the RESYNC REJECTION and is NOT a retryable
    //    queue-full condition: "discard this AU and resume at an IDR". The
    //    session resyncs after a correlation-set invalidation (an undelivered
    //    correlation reached the fixed five-second operational retention
    //    bound - a retention policy, not a latency budget or a qualification
    //    claim - or the outstanding set saturated) and discards non-IDR AUs
    //    until an IDR re-arms the stream. The recovery IDR is still subject to
    //    the timestamp + byte admission; rejected AUs acquire no correlation
    //    mapping and do not consume their timestamps.
    //    A hardware decoder whose picture buffer is off also answers it to an
    //    IDR whose parameter sets need the buffer, until pump() has delivered
    //    the pictures before it. The decoder is then restarted with it on. A
    //    caller that drops that IDR gets the resync rejection until the next.
    //  - invalid_argument is a permanent contract violation (empty payload,
    //    non-increasing/duplicate timestamp, GST_CLOCK_TIME_NONE, use after
    //    close/end_of_stream) and is not retryable with the same arguments.
    //  - channel_decode_failed: the pipeline rejected the data.
    //  - Worker mode: cancelled when close interrupts the handoff, or
    //    channel_decode_timeout on the cold/warm deadline. The backend may have
    //    accepted an in-flight AU before acknowledging it. Do not retry it.
    [[nodiscard]] core::Result<void> submit(const ipc::VideoAccessUnit& access_unit);

    // Signal end of encoded input (drain is completed by pump()). If EOS
    // strands accepted AUs that can never produce output, the observing pump
    // returns ipc_consumer_rejected once and records frames_lost_eos. This is
    // intentional loss reporting, not a terminal pipeline failure.
    // Worker mode may also return cancelled or channel_decode_timeout
    // with the same meanings as submit().
    [[nodiscard]] core::Result<void> end_of_stream();

    // Pull decoded frames and deliver them to the frame callback. `wait` bounds
    // the first pull; the rest drain non-blocking. Returns frames delivered.
    // A worker handoff has its own deadline. It may also return cancelled,
    // channel_decode_timeout as described under submit().
    // channel_caps_unsupported: observed output dimensions differ from the
    // negotiated caps. channel_decode_failed: pipeline error on the bus.
    // ipc_consumer_rejected: accepted AUs were lost to retention/capacity or
    // EOS. Nonterminal, reported once per loss episode observed by pump();
    // inspect report() for cumulative counts and current awaiting_idr state.
    // Resume at a newer IDR when awaiting_idr is true; an IDR accepted before
    // this notice does not erase the notice. Late outputs keep their PTS and
    // cannot acquire recovery metadata. Callbacks already delivered during
    // this pump remain delivered even when a later iteration reports loss;
    // frames_delivered in report() is authoritative across error returns.
    // An output whose own AU is still inside the retention window when its
    // pull returns is delivered even if that same pull expired an older AU;
    // the rest of the outstanding set is then lost as above. An output past
    // its own window is never delivered (no late delivery beyond retention).
    [[nodiscard]] core::Result<std::size_t> pump(core::Milliseconds wait);

    // Idempotent teardown; the destructor runs the same release. Accepted AUs
    // still undelivered are counted in report().frames_lost_close, which
    // stays readable after close(). Worker close waits at most one second for
    // teardown. A detached owner can settle its final counters later. Read
    // report() again after close to refresh the caller's snapshot.
    void close() noexcept;

    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] const DecodeReport& report() const noexcept;

private:
    struct Impl;
    class Worker;
    using OpenProgress = std::function<bool()>;
    explicit DecodeHelper(std::unique_ptr<Impl> impl) noexcept;
    explicit DecodeHelper(std::unique_ptr<Worker> worker) noexcept;
#ifdef AA_DECODE_HELPER_TEST_CLOCK
    // Test-only clock injection. Defined solely for the separate
    // aareceiver-consumer-testclock library that the consumer decode test
    // links; the production aareceiver-consumer library never defines
    // AA_DECODE_HELPER_TEST_CLOCK, so no seam exists there (no data member,
    // no indirection, no symbol).
    using Now = std::function<std::chrono::steady_clock::time_point()>;
    [[nodiscard]] static core::Result<DecodeHelper> open_with_clock(
        DecodeConfig config, Now now, const DecodeWorkerTestHooks* hooks = nullptr);
    [[nodiscard]] static core::Result<DecodeHelper> open_local(DecodeConfig config, Now now,
                                                            const OpenProgress& progress = {},
                                                            bool allow_software_upload = false);
    friend class DecodeHelperTestAccess;
#else
    [[nodiscard]] static core::Result<DecodeHelper> open_local(DecodeConfig config,
                                                            const OpenProgress& progress = {});
#endif

    [[nodiscard]] static std::optional<DecodeReport> probe_backends_local(
        protocol::VideoCodec codec, const OpenProgress& progress);
    [[nodiscard]] core::Result<void> submit_local(
        const ipc::VideoAccessUnit& unit, std::size_t payload_size,
        std::chrono::steady_clock::duration handoff_age = {});
    [[nodiscard]] core::Result<std::size_t> pump_local(core::Milliseconds wait,
                                                       std::size_t max_frames);
    [[nodiscard]] bool backend_drained() const noexcept;
    [[nodiscard]] DecodeReport take_backend_report() noexcept;
    void move_worker_frames_to(std::function<void(DecodedFrame&&)> sink);
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<Worker> worker_;
};

} // namespace aa::consumer
