// SPDX-License-Identifier: GPL-3.0-or-later
// Route A zero-copy decode (docs/gpu-video.md §2-§9): the V4L2 stateful
// decoder behind PR 4a's rules. One decode owner thread per session does every
// backend call under the call watchdog, opens each handle through §8's
// qualified-layout sequence and publishes leased frames into a one-slot,
// latest-wins mailbox. The presentation library imports and retires them.
#pragma once

#include <aa/consumer/gpu/Drain.hpp>
#include <aa/consumer/gpu/FrameLease.hpp>
#include <aa/consumer/gpu/KnownFrame.hpp>
#include <aa/consumer/gpu/LayoutAllowlist.hpp>
#include <aa/consumer/gpu/QualifiedOpen.hpp>
#include <aa/consumer/gpu/Supervisor.hpp>
#include <aa/consumer/gpu/V4l2Device.hpp>
#include <aa/consumer/gpu/ZeroCopyPicture.hpp>
#include <aa/core/Result.hpp>
#include <aa/core/Time.hpp>
#include <aa/ipc/VideoSocket.hpp>
#include <aa/protocol/Protocol.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace aa::consumer::gpu {

class DecoderPrewarm;

inline constexpr const char* kDecoderDevice = "/dev/v4l2-nvdec";

// The GPU path's process-wide state (§9): pool budget and faults, restart
// requests, owner threads still tearing down after close(), and resources that
// must never be released.
class GpuPathState final {
public:
    explicit GpuPathState(GpuPathSupervisor::Budget budget = {});
    ~GpuPathState();
    GpuPathState(const GpuPathState&) = delete;
    GpuPathState& operator=(const GpuPathState&) = delete;
    [[nodiscard]] static const std::shared_ptr<GpuPathState>& process();

    [[nodiscard]] std::optional<Refusal> admit_pool(std::uint64_t capture_generation, std::uint64_t bytes);
    [[nodiscard]] std::optional<Refusal> resize_pool(std::uint64_t capture_generation, std::uint64_t bytes);
    void pool_reclaimed(std::uint64_t capture_generation);
    [[nodiscard]] std::optional<Refusal> report_fault(std::uint64_t capture_generation, Refusal cause);
    void teardown_overdue();
    [[nodiscard]] bool restart_required() const;
    [[nodiscard]] std::uint32_t live_pools() const; // reserved in the budget

    // An owner thread that outlived close(). `finished_by` waits for it.
    void adopt(std::thread owner, std::function<bool(std::chrono::steady_clock::time_point)> finished_by);
    // Joins the adopted owners that finish within `budget` (process exit).
    // Returns how many are still running.
    std::size_t join_retired(std::chrono::milliseconds budget);
    // Holds a quarantined pool, decoder or export alive for the process.
    void keep_forever(std::shared_ptr<void> resource);

private:
    struct Owner {
        std::thread thread;
        std::function<bool(std::chrono::steady_clock::time_point)> finished_by;
    };
    mutable std::mutex mutex_;
    GpuPathSupervisor supervisor_;
    std::vector<Owner> owners_;
    std::vector<std::shared_ptr<void>> kept_;
};

// What the platform provides, shared by the sessions of a process.
struct ZeroCopyRuntime final {
    std::shared_ptr<V4l2Device> device{};
    std::string device_path{kDecoderDevice};
    std::shared_ptr<KnownFrameChecker> checker{}; // the presentation library's
    std::shared_ptr<FenceProbe> fences{};         // null: the sync_file probe
    PlatformFingerprint platform{};
    std::shared_ptr<const LayoutAllowlist> allowlist{}; // null: LayoutAllowlist::shipped()
    // qualification_harness accepts provisional entries: an operator's
    // explicit choice for hardware testing, never a product default.
    OpenAdmission admission{OpenAdmission::production};
    std::shared_ptr<GpuPathState> state{}; // null: GpuPathState::process()
    std::shared_ptr<DecoderPrewarm> prewarm{}; // opt-in for the display process
};

// Whether an explicit zero-copy request for `profile` could run now: runtime
// (decoder, checker, EGL facts, restart state), then layout (a built-in known
// IDR and an allowlist entry for the profile's class). The pool of each handle
// is still checked and validated when it is opened.
[[nodiscard]] std::optional<Refusal> check_zero_copy(const ZeroCopyRuntime& runtime,
                                                     const protocol::VideoProfile& profile);

// #316: the third unknown-parameter-set episode within this window stops the
// stream (codec_unsupported). A healthy stream has none. One that keeps naming
// sets it never sent has one per recovery, and an IDR request is answered in
// well under a second, so three come within a few seconds. Ten seconds holds
// those three with room for a slow answer, while isolated damage, minutes
// apart, never adds up.
inline constexpr std::chrono::milliseconds kUnknownParameterSetWindow{10000};

struct ZeroCopyTiming final {
    std::chrono::milliseconds open_deadline{1000}; // §8
    std::chrono::milliseconds call_limit{500};     // §9 warm watchdog
    std::chrono::milliseconds drain_idle{kDrainIdle};
    std::chrono::milliseconds drain_deadline{1000}; // end of stream and detected changes
    std::chrono::milliseconds retention{5000};      // an accepted AU without output
    // How long a retiring generation's last published picture waits to be
    // taken before it goes back unused and detach is announced.
    std::chrono::milliseconds final_pickup{100};
    std::chrono::milliseconds teardown{1000};       // §9 healthy teardown
    std::chrono::milliseconds unknown_set_window{kUnknownParameterSetWindow}; // #316
};

struct ZeroCopyConfig final {
    protocol::VideoProfile caps{};
    std::function<void(const ZeroCopyPicture&)> on_picture{}; // on the pump() caller's thread
    // §16 gate 7, at the decoder boundary: every decoded picture (without its
    // slot), and every one that never reaches on_picture, with its disposition
    // ("superseded" or "dropped") and cause. From the owner, watchdog or
    // closing thread; must not block.
    std::function<void(const ZeroCopyPicture&)> on_decoded{};
    std::function<void(const ZeroCopyPicture&, std::string_view disposition, std::string_view cause)> on_dropped{};
    // §11 `fence_seen`: the presenter's pass that drew a picture was observed
    // complete. From the owner or render thread; must not block.
    std::function<void(const FrameIdentity&, std::uint64_t observed_ns)> on_fence_seen{};
    // §9 step 2: a capture pool is being retired (stream change, fault, end of
    // stream or close). The presenter drops every frame of this generation and
    // retires what it submitted, within the teardown bound. Called from the
    // owner thread; must not block.
    std::function<void(std::uint64_t capture_generation)> on_detach{};
    // One JSON object per line, from the owner or watchdog thread; must not block.
    std::function<void(std::string)> on_event{};
    // From the watchdog thread when a stalled call has made restart_required
    // visible to the caller, before the stalled generation is torn down; must
    // not block.
    std::function<void()> on_restart_required{};
    ZeroCopyTiming timing{};
    std::uint32_t output_buffers{6};
    std::size_t output_buffer_bytes{ipc::kMaxAccessUnitBytes};
    std::size_t intake_bytes{ipc::kMaxAccessUnitBytes};
    unsigned fault_attempts{3}; // faults without a published frame before the path stops
};

struct ZeroCopyReport final {
    std::uint64_t pictures_published{};
    std::uint64_t pictures_delivered{};
    std::uint64_t superseded{};
    std::uint64_t dropped_credits{};
    std::uint64_t lost_retention{};
    std::uint64_t lost_eos{};
    std::uint64_t lost_close{};
    std::uint64_t lost_stream_change{};
    std::uint64_t lost_fault{};
    std::uint64_t discarded_awaiting_idr{};
    // #316: units the owner dropped because a slice named a PPS (or its SPS)
    // the decoder handle did not know. The units behind them, up to the IDR
    // that opens the next handle, count as lost_stream_change.
    std::uint64_t lost_unknown_parameter_set{};
    std::uint64_t opens{}; // handles armed
    std::uint64_t faults{};
    bool awaiting_idr{};
    std::optional<ErrorCode> worker_fault{}; // terminal: the path stopped
    std::string last_refusal{};              // describe() of the last refusal or fault
    DrainBasis open_drain_basis{DrainBasis::none};
    DrainBasis end_drain_basis{DrainBasis::none};
    std::uint32_t min_capture_buffers{};
    std::uint32_t granted_capture_buffers{};
    // §8 "Decoder input mode": controls the decoder refused, over all opens
    // (each also logged as gpu_decoder_control_refused).
    std::uint64_t decoder_controls_refused{};
    PoolCounters pool{}; // of the current or last pool
};

// One decode session (one stream). One caller thread at a time drives it;
// close() may race a blocked call and returns within the teardown bound.
class ZeroCopySession final {
public:
    // The runtime must pass check_zero_copy; `refused` gets the reason.
    [[nodiscard]] static core::Result<std::unique_ptr<ZeroCopySession>> open(ZeroCopyRuntime runtime,
                                                                             ZeroCopyConfig config,
                                                                             Refusal* refused = nullptr);
    ~ZeroCopySession();
    ZeroCopySession(const ZeroCopySession&) = delete;
    ZeroCopySession& operator=(const ZeroCopySession&) = delete;

    // The DecodeHelper contract: ipc_queue_full (retry), ipc_consumer_rejected
    // (resume at a self-configuring IDR), invalid_argument, or the terminal
    // fault's code.
    [[nodiscard]] core::Result<void> submit(const ipc::VideoAccessUnit& unit);
    [[nodiscard]] core::Result<void> end_of_stream();
    // Delivers the newest published frame, if any, to on_picture. Reports a
    // loss episode once as ipc_consumer_rejected.
    [[nodiscard]] core::Result<std::size_t> pump(core::Milliseconds wait);
    [[nodiscard]] ZeroCopyReport report() const;
    [[nodiscard]] bool drained() const; // end of stream finished
    void close() noexcept;

private:
    struct Shared;
    class Owner;
    explicit ZeroCopySession(std::shared_ptr<Shared> shared);
    std::shared_ptr<Shared> shared_;
    std::thread thread_;
};

} // namespace aa::consumer::gpu
