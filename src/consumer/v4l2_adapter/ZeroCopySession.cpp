// SPDX-License-Identifier: GPL-3.0-or-later
// The zero-copy decode session (docs/gpu-video.md §6-§9). One owner thread per
// session makes every backend call under the call watchdog (#297 F2); the
// caller's submit/pump/close never touch the device. The owner never holds the
// session mutex across a backend call, so a stuck call blocks only the owner.
#include <aa/consumer/gpu/ZeroCopySession.hpp>

#include "StatefulDecoder.hpp"

#include <aa/consumer/gpu/Bitstream.hpp>
#include <aa/consumer/gpu/CallWatchdog.hpp>
#include <aa/consumer/gpu/DecoderPrewarm.hpp>

#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
#include <sstream>
#include <stop_token>
#include <utility>

namespace aa::consumer::gpu {

namespace {

using std::chrono::steady_clock;
using v4l2::Io;
using v4l2::StatefulDecoder;

// OUTPUT timestamps: the built-in known IDR and the flush buffer have reserved
// identities; stream AUs count up from kFirstId.
constexpr std::uint64_t kKnownId = 1;
constexpr std::uint64_t kFlushId = 2;
constexpr std::uint64_t kFirstId = 16;
// #316: recoveries in a row, each from a unit naming a parameter set its
// handle does not know, after which the stream is refused (see feed()).
constexpr unsigned kUnknownSetEpisodes = 3;

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

// An SPS field for a record: -1 when the stream does not state it.
long stated(const std::optional<std::uint32_t>& value) { return value ? static_cast<long>(*value) : -1L; }

long milliseconds_since(steady_clock::time_point from) {
    return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(steady_clock::now() - from).count());
}

class JsonLine final {
public:
    explicit JsonLine(const char* event) { text_ << "{\"event\":\"" << event << '"'; }
    JsonLine& add(const char* key, std::string_view value) {
        text_ << ",\"" << key << "\":\"";
        for (const char c : value) {
            if (c == '"' || c == '\\') {
                text_ << '\\';
            }
            text_ << (static_cast<unsigned char>(c) < 0x20 ? ' ' : c);
        }
        text_ << '"';
        return *this;
    }
    template<class Number>
    JsonLine& number(const char* key, Number value) {
        text_ << ",\"" << key << "\":" << value;
        return *this;
    }
    [[nodiscard]] std::string str() const { return text_.str() + '}'; }

private:
    std::ostringstream text_;
};

// §8 deadline refusals are the only layout refusals worth another attempt.
bool transient(const Refusal& refusal) {
    return refusal.code == GpuRefusal::generation_faulted
        || (refusal.code == GpuRefusal::layout_unqualified
            && (refusal.cause == "validation_timeout" || refusal.cause == "drain_incomplete"));
}

ErrorCode error_code_of(const Refusal& refusal) {
    switch (refusal.code) {
    case GpuRefusal::layout_unqualified:
    case GpuRefusal::not_built: return ErrorCode::channel_unsupported_capability;
    case GpuRefusal::runtime_missing: return ErrorCode::channel_decode_unavailable;
    case GpuRefusal::codec_unsupported: return ErrorCode::codec_unsupported;
    case GpuRefusal::colour_unsupported: return ErrorCode::colour_unsupported;
    case GpuRefusal::crop_unsupported: return ErrorCode::crop_unsupported;
    case GpuRefusal::restart_required: return ErrorCode::restart_required;
    default: return ErrorCode::channel_decode_failed;
    }
}

struct Unit {
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};
    std::vector<std::uint8_t> data;
    AccessUnitInfo info;
    steady_clock::time_point accepted{};
};

// A parameter set the handle does not run with. A repeat of the running ones,
// as sent before every IDR, is not a change.
bool changes_configuration(const Unit& unit, const std::vector<std::vector<std::uint8_t>>& active) {
    return std::any_of(unit.info.parameter_sets.begin(), unit.info.parameter_sets.end(), [&active](const auto& set) {
        return std::find(active.begin(), active.end(), set) == active.end();
    });
}

bool eligible(const Unit& unit, protocol::VideoCodec codec) {
    return unit.info.random_access && unit.info.self_configuring(codec) && unit.info.sequence.has_value();
}

struct Meta {
    std::uint64_t frame{};
    std::uint64_t sequence{};
    std::uint64_t timestamp_ns{};
    ResolvedColour colour{};
    steady_clock::time_point accepted{};
    std::uint64_t submitted_ns{};
};

// The pool's side of one decoder handle. requeue() runs only on the owner.
class DecoderBackend final : public PoolBackend {
public:
    explicit DecoderBackend(std::shared_ptr<StatefulDecoder> decoder) : decoder_(std::move(decoder)) {}
    void requeue(std::uint32_t buffer_index) override {
        if (decoder_->queue_capture(buffer_index) != Io::ok) {
            failed_ = true;
        }
    }
    void close_fd(int fd) override { ::close(fd); }
    [[nodiscard]] bool failed() const noexcept { return failed_; }

private:
    const std::shared_ptr<StatefulDecoder> decoder_;
    bool failed_{}; // owner thread only
};

struct Handle {
    std::uint64_t generation{};
    std::shared_ptr<StatefulDecoder> decoder;
    std::shared_ptr<DecoderBackend> backend;
    std::shared_ptr<CapturePool> pool;
    std::unique_ptr<QualifiedOpen> open;
    SequenceInfo sequence{};
    std::vector<std::vector<std::uint8_t>> parameter_sets; // the configuration the handle opened with
    std::set<std::uint32_t> decodable_pps;                 // PPS IDs of those whose SPS is there too
    // A unit was dropped for naming an unknown set: later ones wait for an entry.
    bool awaiting_entry{};
    ResolvedColour colour{};
    std::map<std::uint64_t, Meta> in_flight; // by OUTPUT timestamp, oldest first
    std::uint64_t next_id{kFirstId};
    std::optional<DrainTracker> drain; // armed once the flush buffer is queued
    // Set when the end of the stream or a change first asks for the drain.
    std::optional<Clock::time_point> drain_deadline;
    bool drain_for_change{};
};

struct Retiring {
    Handle handle;
    // Until detach is announced: how long the mailbox may still deliver this
    // generation's last picture. After it: the teardown deadline.
    Clock::time_point deadline{};
    bool detached{};
};

} // namespace

struct ZeroCopySession::Shared {
    ZeroCopyRuntime runtime;
    ZeroCopyConfig config;
    std::uint64_t stream_id{};

    std::mutex mutex;
    std::condition_variable_any changed;
    // caller -> owner
    std::deque<Unit> intake;
    std::size_t intake_bytes{};
    std::optional<std::uint64_t> last_timestamp;
    // The H.264 slice-header fields of the parameter sets the stream has defined,
    // for picture boundaries inside a unit that carries none of its own.
    SliceContext slice_context;
    bool need_entry{true};
    // A unit was refused for want of an entry since the last accepted one: the
    // intake does not continue past what it holds.
    bool intake_gap{};
    bool eos_requested{};
    // Set with eos_requested: the end-of-stream drain's absolute deadline.
    Clock::time_point eos_deadline{};
    std::stop_source stop;
    std::stop_source prewarm_wait_changed;
    bool closed{};
    // owner -> caller
    LatestMailbox<ZeroCopyPicture> mailbox;
    bool loss_notice{};
    bool drained{};
    bool stop_acknowledged{};
    bool finished{};
    std::optional<ErrorCode> terminal;
    ZeroCopyReport report;
    std::weak_ptr<CapturePool> pool;

    // A decoded picture that will not reach the caller. Not under the mutex:
    // it also returns an unused lease.
    void dropped(std::optional<ZeroCopyPicture>& picture, const char* disposition, const char* cause) const {
        if (picture && config.on_dropped) {
            ZeroCopyPicture record = *picture;
            record.slot.reset();
            config.on_dropped(record, disposition, cause);
        }
        picture.reset();
    }
    void emit(const JsonLine& line) const {
        if (config.on_event) {
            config.on_event(line.str());
        }
    }
    // Caller holds mutex.
    bool decoder_open_cancelled_locked() const {
        return closed || terminal || (eos_requested && Clock::now() >= eos_deadline);
    }
    // Caller holds mutex.
    void stop_path_locked(ErrorCode code, const std::string& why) {
        if (!terminal || code == ErrorCode::restart_required) {
            terminal = code;
            report.worker_fault = code;
            report.last_refusal = why;
        }
        prewarm_wait_changed.request_stop();
        changed.notify_all();
    }
    void stop_path(const Refusal& refusal) {
        const std::lock_guard lock{mutex};
        stop_path_locked(error_code_of(refusal), describe(refusal));
    }
    void loss_locked() {
        need_entry = true;
        report.awaiting_idr = true;
        loss_notice = true;
        changed.notify_all();
    }
};

class ZeroCopySession::Owner final {
public:
    explicit Owner(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}

    void run() {
        const auto shared = shared_;
        watchdog_ = std::make_shared<CallWatchdog>(
            [shared](const std::string& call) { stalled(*shared, call); }, shared->config.timing.open_deadline);
        device_ = std::make_shared<WatchedDevice>(shared->runtime.device, watchdog_);
        // Create the owner and its watchdog thread before starting a session
        // pre-warm. The watchdog stays idle until the first backend call.
        if (shared->runtime.prewarm && !shared->stop.stop_requested()) {
            shared->runtime.prewarm->start(DecoderPrewarm::Trigger::session);
        }
        for (;;) {
            {
                const std::lock_guard lock{shared_->mutex};
                if (shared_->stop.stop_requested()) {
                    break;
                }
            }
            bool progressed = retire_tick();
            if (terminal()) {
                abandon_or_retire_current();
            } else if (watchdog_->stalled()) {
                // The watchdog's handler is publishing the stall: nothing more
                // is opened or serviced.
            } else if (handle_) {
                progressed = service() || progressed;
            } else {
                progressed = entry() || progressed;
            }
            if (!progressed) {
                std::unique_lock lock{shared_->mutex};
                shared_->changed.wait_for(lock, std::chrono::milliseconds{1});
            }
        }
        shut_down();
    }

private:
    static void stalled(Shared& shared, const std::string& call) {
        shared.runtime.state->teardown_overdue();
        std::shared_ptr<CapturePool> pool;
        std::optional<ZeroCopyPicture> pending;
        {
            const std::lock_guard lock{shared.mutex};
            shared.stop_path_locked(ErrorCode::restart_required,
                                    describe(Refusal{GpuRefusal::restart_required, "decoder_call_blocked:" + call}));
            ++shared.report.faults;
            pool = shared.pool.lock();
            // Together with the terminal state: no pump() takes it any more.
            pending = shared.mailbox.take();
        }
        if (shared.config.on_restart_required) {
            shared.config.on_restart_required();
        }
        if (pool) {
            pool->fault_generation(Refusal{GpuRefusal::restart_required, "decoder_call_blocked"});
        }
        // After the fault, so returning the unused lease never requeues it.
        shared.dropped(pending, "dropped", "decoder_call_blocked");
        shared.emit(JsonLine{"gpu_fault"}.add("cause", "decoder_call_blocked").add("call", call).add("result",
                                                                                                 "restart_required"));
    }

    [[nodiscard]] bool terminal() {
        const std::lock_guard lock{shared_->mutex};
        return shared_->terminal.has_value();
    }
    [[nodiscard]] bool stopping() {
        const std::lock_guard lock{shared_->mutex};
        return shared_->stop.stop_requested() || shared_->terminal.has_value();
    }

    void abandon_or_retire_current() {
        if (!handle_) {
            return;
        }
        Handle handle = std::move(*handle_);
        handle_.reset();
        count_lost(handle, &ZeroCopyReport::lost_fault);
        drop_mailbox();
        retire(std::move(handle));
    }

    void abandon(Handle handle) {
        // §9: resources a blocked call may still use are kept for good.
        if (handle.decoder) {
            handle.decoder->abandon();
            shared_->runtime.state->keep_forever(handle.decoder);
        }
        if (handle.pool) {
            handle.pool->fault_generation(Refusal{GpuRefusal::restart_required, "abandoned"});
            shared_->runtime.state->keep_forever(handle.pool);
        }
    }

    void drop_mailbox() {
        std::optional<ZeroCopyPicture> pending;
        {
            const std::lock_guard lock{shared_->mutex};
            pending = shared_->mailbox.take();
        }
        shared_->dropped(pending, "dropped", "generation_retired");
    }

    void count_lost(const Handle& handle, std::uint64_t ZeroCopyReport::*counter) {
        const std::lock_guard lock{shared_->mutex};
        shared_->report.*counter += handle.in_flight.size();
    }

    void retire(Handle handle) {
        if (watchdog_->stalled()) {
            abandon(std::move(handle));
            return;
        }
        if (!handle.pool) {
            if (handle.decoder) {
                static_cast<void>(close_and_release(*handle.decoder, handle.generation));
            }
            return;
        }
        handle.pool->stop_admission();
        {
            const std::lock_guard lock{shared_->mutex};
            shared_->report.pool = handle.pool->counters();
        }
        Retiring retiring{std::move(handle), Clock::now() + shared_->config.timing.final_pickup, false};
        static_cast<void>(detach(retiring));
        retiring_.push_back(std::move(retiring));
    }

    // §9 steps 1-2: the mailbox entry of the generation is resolved first (the
    // caller takes it, or after `final_pickup` it goes back unused); only then
    // is detach announced and the teardown clock started. A caller that never
    // pumps therefore cannot run out the teardown with a frame it never had.
    bool detach(Retiring& retiring) {
        std::optional<ZeroCopyPicture> unclaimed;
        {
            const std::lock_guard lock{shared_->mutex};
            const ZeroCopyPicture* pending = shared_->mailbox.peek();
            if (pending != nullptr
                && pending->slot->frame().identity.capture_generation == retiring.handle.generation) {
                if (!shared_->stop.stop_requested() && Clock::now() < retiring.deadline) {
                    return false;
                }
                unclaimed = shared_->mailbox.take();
                ++shared_->report.superseded;
            }
        }
        shared_->dropped(unclaimed, "dropped", "unclaimed_at_retire");
        if (shared_->config.on_detach) {
            shared_->config.on_detach(retiring.handle.generation);
        }
        retiring.detached = true;
        retiring.deadline = Clock::now() + shared_->config.timing.teardown;
        return true;
    }

    // §9 healthy shutdown of retired handles, one non-blocking step each.
    bool retire_tick() {
        bool progressed = false;
        for (auto it = retiring_.begin(); it != retiring_.end();) {
            Handle& handle = it->handle;
            if (watchdog_->stalled()) {
                // Nothing reaches the device any more: no teardown is proven.
                abandon(std::move(handle));
                it = retiring_.erase(it);
                progressed = true;
                continue;
            }
            if (!it->detached) {
                if (!detach(*it)) {
                    ++it;
                    continue;
                }
                progressed = true;
            }
            const auto teardown = handle.pool->shutdown(it->deadline);
            if (teardown == CapturePool::Teardown::pending) {
                ++it;
                continue;
            }
            progressed = true;
            const PoolCounters counters = handle.pool->counters();
            {
                const std::lock_guard lock{shared_->mutex};
                shared_->report.pool = counters;
            }
            if (teardown == CapturePool::Teardown::reclaimed) {
                const bool closed = close_and_release(*handle.decoder, handle.generation);
                shared_->emit(JsonLine{closed ? "gpu_pool_reclaimed" : "gpu_pool_unresolved"}
                                  .number("capture_generation", handle.generation));
                if (!closed) {
                    abandon(std::move(handle));
                    shared_->stop_path(Refusal{GpuRefusal::restart_required, "teardown_unresolved"});
                }
            } else {
                // Quarantined buffers keep the pool live in the budget; a
                // teardown stuck without them needs a process restart.
                const bool quarantined = counters.buffers_quarantined != 0;
                const std::uint64_t generation = handle.generation;
                if (!quarantined) {
                    shared_->runtime.state->teardown_overdue();
                }
                abandon(std::move(handle));
                shared_->emit(JsonLine{"gpu_pool_unresolved"}
                                  .number("capture_generation", generation)
                                  .number("buffers_quarantined", counters.buffers_quarantined));
                if (shared_->runtime.state->restart_required()) {
                    shared_->stop_path(Refusal{GpuRefusal::restart_required, "teardown_overdue"});
                }
            }
            it = retiring_.erase(it);
        }
        return progressed;
    }

    // A fault of the running generation (§9).
    void fault(Refusal cause, std::uint64_t ZeroCopyReport::*lost = &ZeroCopyReport::lost_fault) {
        if (watchdog_->stalled()) {
            return; // restart_required already: the main loop abandons the handle
        }
        Handle handle = std::move(*handle_);
        handle_.reset();
        const auto issued = shared_->runtime.state->report_fault(handle.generation, cause);
        shared_->emit(JsonLine{"gpu_fault"}
                          .add("cause", describe(cause))
                          .add("detail", handle.decoder ? handle.decoder->last_error() : std::string{})
                          .number("capture_generation", handle.generation));
        count_lost(handle, lost);
        drop_mailbox();
        handle.pool->fault_generation(cause);
        retire(std::move(handle));
        ++fault_streak_;
        const std::lock_guard lock{shared_->mutex};
        ++shared_->report.faults;
        shared_->report.last_refusal = describe(cause);
        shared_->loss_locked();
        if (issued && issued->code == GpuRefusal::restart_required) {
            shared_->stop_path_locked(ErrorCode::restart_required, describe(*issued));
        } else if (cause.code == GpuRefusal::colour_unsupported || cause.code == GpuRefusal::layout_unqualified
                   || cause.code == GpuRefusal::restart_required) {
            shared_->stop_path_locked(error_code_of(cause), describe(cause));
        } else if (fault_streak_ >= shared_->config.fault_attempts) {
            shared_->stop_path_locked(ErrorCode::channel_decode_failed, describe(cause));
        }
    }

    // No handle: wait for an eligible AU and open one for it.
    bool entry() {
        std::deque<Unit> expired; // freed outside the mutex
        Unit* held = nullptr;
        {
            const std::lock_guard lock{shared_->mutex};
            if (shared_->intake.empty()) {
                if (shared_->eos_requested && !shared_->drained) {
                    shared_->drained = true;
                    shared_->changed.notify_all();
                    return true;
                }
                return false;
            }
            if (shared_->eos_requested && Clock::now() >= shared_->eos_deadline) {
                // No handle is opened past the end of stream's deadline.
                shared_->report.lost_eos += shared_->intake.size();
                shared_->report.end_drain_basis = DrainBasis::none;
                shared_->report.last_refusal = "drain_incomplete";
                shared_->loss_notice = true;
                expired.swap(shared_->intake);
                shared_->intake_bytes = 0;
                shared_->changed.notify_all();
                return true;
            }
            Unit& front = shared_->intake.front();
            if (!eligible(front, shared_->config.caps.codec)) {
                // §8: units that cannot enter a new handle are dropped, once.
                shared_->intake_bytes -= front.data.size();
                shared_->intake.pop_front();
                ++shared_->report.lost_stream_change;
                shared_->loss_locked();
                return true;
            }
            held = &front; // only the owner pops; push_back keeps references
        }
        open_handle(*held);
        return true;
    }

    bool wait_for_prewarm(const DecoderPrewarm::Opening& opening) {
        // Both opens can load NVIDIA's plugin and libraries. Wait before
        // starting either the qualified-open deadline or the call watchdog.
        const auto started = Clock::now();
        const auto emit_wait = [&](const char* outcome) {
            shared_->emit(JsonLine{"gpu_decoder_prewarm_wait"}
                              .add("result", outcome)
                              .number("duration_ms", milliseconds_since(started)));
        };
        bool interrupted = false;
        for (;;) {
            std::stop_token changed;
            auto deadline = Clock::time_point::max();
            bool cancelled;
            {
                const std::lock_guard lock{shared_->mutex};
                cancelled = shared_->decoder_open_cancelled_locked();
                changed = shared_->prewarm_wait_changed.get_token();
                if (shared_->eos_requested) {
                    deadline = shared_->eos_deadline;
                }
            }
            if (cancelled) {
                if (interrupted) {
                    emit_wait("cancelled");
                }
                return false;
            }
            const auto result = opening.wait(changed, deadline);
            switch (result) {
            case DecoderPrewarm::Wait::interrupted:
                interrupted = true;
                continue; // EOS can shorten the wait without ending it.
            case DecoderPrewarm::Wait::session_deadline:
                emit_wait("eos_deadline");
                return false;
            case DecoderPrewarm::Wait::finished: emit_wait("finished"); break;
            case DecoderPrewarm::Wait::timed_out: emit_wait("timed_out"); break;
            case DecoderPrewarm::Wait::skipped: emit_wait("skipped_stuck_prewarm"); break;
            case DecoderPrewarm::Wait::none: break;
            }
            return true;
        }
    }

    // §8 "Opening a qualified-layout handle", steps 0-5.
    void open_handle(const Unit& held) {
        const DecoderPrewarm::Opening opening{shared_->runtime.prewarm.get()};
        if (shared_->runtime.prewarm && !wait_for_prewarm(opening)) {
            return;
        }
        const auto& config = shared_->config;
        const auto& timing = config.timing;
        watchdog_->set_limit(timing.open_deadline);
        const auto opened_at = steady_clock::now();
        const SequenceInfo sequence = *held.info.sequence;
        Handle handle;
        handle.generation = next_capture_generation();
        handle.sequence = sequence;
        handle.parameter_sets = held.info.parameter_sets;
        handle.decodable_pps = usable_pps(config.caps.codec, handle.parameter_sets);
        handle.open = std::make_unique<QualifiedOpen>(handle.generation, opened_at, timing.open_deadline,
                                                      shared_->runtime.admission, timing.drain_idle);
        QualifiedOpen& open = *handle.open;
        JsonLine line{"gpu_open"};
        line.number("capture_generation", handle.generation)
            .number("coded_width", sequence.coded_width)
            .number("coded_height", sequence.coded_height)
            .number("profile_idc", int{sequence.profile_idc})
            .number("level_idc", int{sequence.level_idc})
            // The SPS fields behind the decoded picture buffer verdict (-1: not
            // stated), and that verdict over all the AU's parameter sets.
            .number("poc_type", held.info.order.poc_type ? int{*held.info.order.poc_type} : -1)
            .number("max_num_reorder", stated(held.info.order.max_num_reorder))
            .number("max_references", stated(held.info.order.max_references))
            .add("dpb_gate", dpb_verdict_name(held.info.dpb))
            .add("admission", shared_->runtime.admission == OpenAdmission::production ? "production"
                                                                                       : "qualification_harness");
        const char* phase = "open_device"; // reported with a refusal
        bool unproven = false;             // the GPU may still read the allocations
        const auto refuse = [&](const Refusal& refusal) {
            line.add("phase", phase);
            open_failed(std::move(handle), refusal, line, opened_at, unproven);
        };
        const auto mark = [&](const char* key) { line.number(key, milliseconds_since(opened_at)); };
        const auto colour = resolve_colour(sequence.colour, sequence.visible.height);
        if (colour.refusal) {
            return refuse(*colour.refusal);
        }
        handle.colour = *colour.colour;
        if (auto refused = open.hold(HeldAu{held.frame, held.info.random_access,
                                            held.info.self_configuring(config.caps.codec), config.caps.codec,
                                            sequence.bit_depth, sequence.coded_width, sequence.coded_height,
                                            held.data.size()})) {
            return refuse(*refused);
        }
        const KnownIdr* known = find_known_idr(config.caps.codec, sequence.bit_depth, sequence.visible.width,
                                               sequence.visible.height);
        if (known == nullptr) {
            return refuse(Refusal{GpuRefusal::layout_unqualified, "known_idr_unavailable"});
        }
        {
            const std::lock_guard lock{shared_->mutex};
            if (shared_->decoder_open_cancelled_locked()) {
                return;
            }
        }
        // §8 "Decoder input mode": whole access units always; no decoded
        // picture buffer only for a stream whose parameter sets prove decode
        // order and a single reference. The mode lasts for the handle, so it
        // is also the mode of the built-in picture below, which must pass the
        // same gate by its own SPS; one that does not (the built-in H.265
        // pictures state a buffer of three) opens the handle with the buffer kept.
        const bool dpb_off = held.info.dpb == DpbVerdict::skippable
            && inspect_access_unit(config.caps.codec, known->access_unit).dpb == DpbVerdict::skippable;
        const v4l2::InputMode mode{true, dpb_off};
        // The process-wide latch: after any unresolved decoder teardown no
        // NVIDIA decoder opens until a restart (review of #366, round 3).
        if (shared_->runtime.state->restart_required()) {
            return refuse(Refusal{GpuRefusal::restart_required, "restart_pending"});
        }
        auto decoder = StatefulDecoder::open(device_, shared_->runtime.device_path, config.caps.codec,
                                             config.output_buffers, config.output_buffer_bytes, mode);
        if (auto* refused = std::get_if<Refusal>(&decoder)) {
            if (refused->code == GpuRefusal::restart_required) {
                // The refused open could not tear its decoder down (review of
                // #366): kept for good, and no zero-copy open until a restart.
                shared_->runtime.state->teardown_overdue();
                shared_->emit(JsonLine{"gpu_pool_unresolved"}
                                  .number("capture_generation", handle.generation)
                                  .add("cause", refused->cause));
            }
            return refuse(*refused);
        }
        handle.decoder = std::move(std::get<std::unique_ptr<StatefulDecoder>>(decoder));
        StatefulDecoder& device = *handle.decoder;
        mark("device_open_at_ms");
        record_input_mode(handle.generation, device.input_mode(), line);
        const auto device_failed = [&] {
            return Refusal{GpuRefusal::generation_faulted, "decoder_error:" + device.last_error()};
        };
        // Step 1: the built-in known IDR, and the one allowed SOURCE_CHANGE. The
        // empty flush buffer goes with it: the L4T R39.2.2 decoder raises no
        // SOURCE_CHANGE and decodes nothing for a lone access unit (measured,
        // docs/gpu-video.md §8 "Drain completion").
        phase = "source_change";
        if (device.queue_output(known->access_unit, kKnownId) != Io::ok
            || device.queue_output({}, kFlushId) != Io::ok) {
            return refuse(device_failed());
        }
        if (auto refused = open.known_idr_submitted(kKnownId)) {
            return refuse(*refused);
        }
        std::optional<PoolCheck> check;
        std::optional<v4l2::CaptureSetup> setup;
        // The flush is already queued: its EOS may come out ahead of the
        // SOURCE_CHANGE, and then belongs to the drain below.
        bool early_eos = false;
        while (!check) {
            bool progressed = false;
            bool error = false;
            for (Io io = device.dequeue_output(error); io != Io::again; io = device.dequeue_output(error)) {
                if (io == Io::failed || error) {
                    return refuse(device_failed());
                }
                progressed = true;
            }
            v4l2::Event event;
            // Exactly the events handled are dequeued: the ones behind the
            // first SOURCE_CHANGE belong to the drain below.
            while (!check) {
                const Io io = device.dequeue_event(event);
                if (io == Io::again) {
                    break;
                }
                if (io == Io::failed) {
                    return refuse(device_failed());
                }
                progressed = true;
                if (!event.source_change) {
                    early_eos = early_eos || event.end_of_stream;
                    continue;
                }
                mark("source_change_at_ms");
                if (auto refused = open.source_change()) {
                    return refuse(*refused);
                }
                // §9: capacity is reserved, on an upper bound, before the pool is
                // allocated or touched; the bytes are reconciled right after.
                auto captured = device.setup_capture(kCaptureExtra, [&](std::uint64_t bound) {
                    return shared_->runtime.state->admit_pool(handle.generation, bound);
                });
                if (auto* refused = std::get_if<Refusal>(&captured)) {
                    return refuse(*refused);
                }
                setup = std::get<v4l2::CaptureSetup>(std::move(captured));
                if (auto refused = shared_->runtime.state->resize_pool(handle.generation, allocated(setup->pool))) {
                    return refuse(*refused);
                }
                line.add("capture_format", setup->pixelformat)
                    .number("pool_width", setup->pool.coded_width)
                    .number("pool_height", setup->pool.coded_height)
                    .number("min_buffers", setup->min_buffers)
                    .number("granted", setup->granted)
                    .number("g_fmt_colorspace", setup->colorspace)
                    .number("g_fmt_quantization", setup->quantization);
                if (setup->pool.visible != Rect{0, 0, sequence.visible.width, sequence.visible.height}) {
                    return refuse(setup->pool.visible.x != 0 || setup->pool.visible.y != 0
                                      ? Refusal{GpuRefusal::crop_unsupported, "crop_origin"}
                                      : Refusal{GpuRefusal::layout_unqualified, "pool_check:visible"});
                }
                LayoutQuery query{shared_->runtime.platform, DecoderRoute::v4l2, config.caps.codec,
                                  sequence.bit_depth, setup->pool.coded_width, setup->pool.coded_height};
                const LayoutAllowlist& allowlist =
                    shared_->runtime.allowlist ? *shared_->runtime.allowlist : LayoutAllowlist::shipped();
                const LayoutLookup lookup = shared_->runtime.admission == OpenAdmission::qualification_harness
                    ? allowlist.find_for_qualification_harness(query)
                    : allowlist.find(query);
                if (lookup.refusal) {
                    return refuse(*lookup.refusal);
                }
                check = check_pool(*lookup.layout, setup->pool);
                if (auto refused = open.pool_allocated(*check)) {
                    return refuse(*refused);
                }
                mark("pool_at_ms");
            }
            if (auto refused = open.tick(Clock::now())) {
                return refuse(*refused);
            }
            if (stopping()) {
                return refuse(Refusal{GpuRefusal::generation_faulted, "closed"});
            }
            idle(progressed);
        }
        // Step 2: the drain of the known IDR, with the buffers still queued.
        phase = "drain";
        if (auto refused = open.drain_issued(device.outputs_queued(), Clock::now())) {
            return refuse(*refused);
        }
        const auto drain_at = steady_clock::now();
        if (early_eos) {
            open.eos_event(Clock::now());
        }
        while (!open.drain_complete(Clock::now())) {
            bool progressed = false;
            bool error = false;
            for (Io io = device.dequeue_output(error); io != Io::again; io = device.dequeue_output(error)) {
                if (io == Io::failed || error) {
                    return refuse(device_failed());
                }
                progressed = true;
                if (auto refused = open.output_returned(Clock::now())) {
                    return refuse(*refused);
                }
            }
            v4l2::Event event;
            for (Io io = device.dequeue_event(event); io != Io::again; io = device.dequeue_event(event)) {
                if (io == Io::failed) {
                    return refuse(device_failed());
                }
                progressed = true;
                if (event.source_change) {
                    if (auto refused = open.source_change()) {
                        return refuse(*refused);
                    }
                }
                if (event.end_of_stream) {
                    open.eos_event(Clock::now());
                }
            }
            v4l2::Dequeued picture;
            for (Io io = device.dequeue_capture(picture); io != Io::again; io = device.dequeue_capture(picture)) {
                if (io == Io::failed || picture.offsets_moved) {
                    return refuse(picture.offsets_moved
                                      ? Refusal{GpuRefusal::layout_unqualified, "pool_check:plane_offsets_moved"}
                                      : device_failed());
                }
                progressed = true;
                const auto identity = device.recorded(picture.index);
                const CaptureEvent captured{picture.index, identity.value_or(BufferIdentity{}), picture.bytesused,
                                            picture.last, picture.error,
                                            picture.timestamp == kKnownId
                                                ? std::optional<std::uint64_t>{kKnownId}
                                                : std::nullopt};
                if (auto refused = open.capture_dequeued(captured, Clock::now())) {
                    return refuse(*refused);
                }
                if (picture.bytesused == 0 && !picture.last && device.queue_capture(picture.index) != Io::ok) {
                    return refuse(device_failed());
                }
            }
            if (auto refused = open.tick(Clock::now())) {
                return refuse(*refused);
            }
            if (stopping()) {
                return refuse(Refusal{GpuRefusal::generation_faulted, "closed"});
            }
            idle(progressed);
        }
        const auto gap = open.drain()->longest_gap();
        const bool eos_event = open.drain()->eos_seen();
        if (auto refused = open.finish_drain(Clock::now())) {
            return refuse(*refused);
        }
        line.add("drain_method", "empty_output_buffer")
            .add("drain_basis", drain_basis_name(open.drain_basis()))
            .number("drain_ms", milliseconds_since(drain_at))
            .number("drain_longest_gap_us", gap.count())
            .number("drain_eos_event", eos_event ? 1 : 0);
        // Step 2: the known picture through the real import path.
        phase = "known_frame_check";
        const std::uint32_t known_index = *open.known_frame_index();
        const auto buffer =
            std::find_if(check->buffers.begin(), check->buffers.end(),
                         [known_index](const QualifiedBuffer& each) { return each.index == known_index; });
        if (buffer == check->buffers.end()) {
            return refuse(Refusal{GpuRefusal::layout_unqualified, "unrecorded_buffer"});
        }
        GpuFrame frame = buffer->layout;
        frame.colour = ResolvedColour{ColourMatrix::bt709, ColourRange::limited, ChromaSiting::left, false, false, false};
        frame.identity = FrameIdentity{shared_->stream_id, handle.generation, known_index, 0, 0, 0};
        mark("drained_at_ms");
        const auto check_at = steady_clock::now();
        KnownFrameVerdict verdict;
        {
            const CallWatchdog::Scope scope{*watchdog_, "known_frame_check"};
            verdict = shared_->runtime.checker->check(frame);
        }
        line.number("known_check_ms", milliseconds_since(check_at))
            .number("known_pixels_compared", verdict.pixels.compared)
            .number("known_pixels_mismatched", verdict.pixels.mismatched)
            .number("known_max_error", verdict.pixels.max_error);
        if (!verdict.detail.empty()) {
            line.add("known_detail", verdict.detail);
        }
        if (watchdog_->stalled()) {
            return refuse(Refusal{GpuRefusal::restart_required, "known_frame_check_blocked"});
        }
        // The checker's GPU use of the allocation is over only with a valid
        // finish witness; without one the handle is never closed (§9).
        const bool retired = ContextFinished::witness_valid(verdict.witness);
        if (verdict.gpu_touched && !retired) {
            line.add("known_frame_gpu_use", "unproven");
            unproven = true;
        }
        if (auto refused = open.known_frame_checked(verdict.imported && verdict.pixels.pass())) {
            return refuse(*refused);
        }
        // Step 3: its retirement, then restart without REQBUFS.
        phase = "restart";
        if (auto refused = open.known_frame_retired(retired)) {
            return refuse(*refused);
        }
        mark("checked_at_ms");
        if (!device.restart()) {
            return refuse(device_failed());
        }
        const auto identities = device.observe_identities();
        if (!identities) {
            return refuse(Refusal{GpuRefusal::layout_unqualified, "pool_identity_changed"});
        }
        mark("restarted_at_ms");
        if (auto refused = open.restarted(false, *identities)) {
            return refuse(*refused);
        }
        // Steps 4-5: the held AU carries every active header itself.
        phase = "held_au";
        if (auto refused = open.submit_held(held.info.self_configuring(config.caps.codec), Clock::now())) {
            return refuse(*refused);
        }
        handle.backend = std::make_shared<DecoderBackend>(handle.decoder);
        CapturePool::Dependencies dependencies;
        dependencies.backend = handle.backend;
        dependencies.fences = shared_->runtime.fences;
        const auto state = shared_->runtime.state;
        dependencies.keep_unresolved_exports = [state](std::vector<int> fds) {
            state->keep_forever(std::make_shared<std::vector<int>>(std::move(fds)));
        };
        if (shared_->config.on_fence_seen) {
            dependencies.fence_seen = [seen = shared_->config.on_fence_seen](const FrameIdentity& identity,
                                                                             Clock::time_point at) {
                seen(identity, static_cast<std::uint64_t>(
                                   std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count()));
            };
        }
        handle.pool = CapturePool::create(CapturePoolConfig{shared_->stream_id, handle.generation}, check->buffers,
                                          std::move(dependencies));
        if (!handle.pool) {
            return refuse(Refusal{GpuRefusal::layout_unqualified, "pool_check:empty"});
        }
        handle.decoder->release_exports();
        {
            const std::lock_guard lock{shared_->mutex};
            shared_->pool = handle.pool;
            ++shared_->report.opens;
            shared_->report.open_drain_basis = open.drain_basis();
            shared_->report.min_capture_buffers = setup->min_buffers;
            shared_->report.granted_capture_buffers = setup->granted;
            // The held AU may have been queued before the loss it recovers
            // from: intake continues from it, unless a unit was refused since.
            if (!shared_->intake_gap) {
                shared_->need_entry = false;
            }
            shared_->report.awaiting_idr = shared_->need_entry;
        }
        watchdog_->set_limit(timing.call_limit);
        handle_.emplace(std::move(handle));
        shared_->emit(line.add("result", "armed").number("open_ms", milliseconds_since(opened_at)));
    }

    // The effective settings, on gpu_open; each refused control also as
    // gpu_decoder_control_refused with those settings. A refusal costs latency,
    // not correctness. input_mode names what is left:
    //   held          complete frames refused: the decoder's default, a
    //                 picture waits for the next access unit;
    //   held_dpb_off  the same, but DISABLE_DPB was asked and taken;
    //   partial       complete frames taken, DISABLE_DPB refused: a POC type 0
    //                 stream keeps a hold.
    void record_input_mode(std::uint64_t generation, const v4l2::InputModeResult& mode, JsonLine& line) {
        using v4l2::ControlResult;
        const char* complete_frames = v4l2::control_result_name(mode.complete_frames);
        const char* disable_dpb = v4l2::control_result_name(mode.disable_dpb);
        line.add("complete_frames", complete_frames).add("disable_dpb", disable_dpb);
        const char* left = mode.complete_frames == ControlResult::applied ? "partial"
            : mode.disable_dpb == ControlResult::applied                  ? "held_dpb_off"
                                                                          : "held";
        unsigned refused = 0;
        const auto report = [&](ControlResult result, const char* control, int error) {
            if (result != ControlResult::refused) {
                return;
            }
            ++refused;
            shared_->emit(JsonLine{"gpu_decoder_control_refused"}
                              .number("capture_generation", generation)
                              .add("control", control)
                              .number("errno", error)
                              .add("input_mode", left)
                              .add("complete_frames", complete_frames)
                              .add("disable_dpb", disable_dpb));
        };
        report(mode.complete_frames, "complete_frames", mode.complete_frames_errno);
        report(mode.disable_dpb, "disable_dpb", mode.disable_dpb_errno);
        if (refused != 0) {
            const std::lock_guard lock{shared_->mutex};
            shared_->report.decoder_controls_refused += refused;
        }
    }

    // Distinct allocations of an observed pool (planes may share one).
    static std::uint64_t allocated(const ObservedPool& pool) {
        std::map<std::uint64_t, std::uint64_t> by_inode;
        for (const ObservedBuffer& buffer : pool.buffers) {
            for (const ObservedPlane& plane : buffer.planes) {
                by_inode[plane.inode] = plane.allocation_size;
            }
        }
        std::uint64_t bytes = 0;
        for (const auto& [inode, size] : by_inode) {
            bytes += size;
        }
        return bytes;
    }

    // §9: a decoder's reservation returns to the budget only when it is proven
    // closed; a close given up by the watchdog is not. A close that does not
    // finish keeps what the library still holds outside the budget, so it
    // latches a process restart (review of #366).
    bool close_and_release(StatefulDecoder& decoder, std::uint64_t generation) {
        if (!decoder.close() || watchdog_->stalled()) {
            shared_->runtime.state->teardown_overdue();
            return false;
        }
        shared_->runtime.state->pool_reclaimed(generation);
        return true;
    }

    // Keeps a handle whose allocations the GPU may still be reading: decoder
    // and exports are never closed, and the pool stays in the live budget.
    void quarantine_open(Handle handle, const Refusal& refusal) {
        const std::uint64_t generation = handle.generation;
        static_cast<void>(shared_->runtime.state->report_fault(generation, refusal));
        abandon(std::move(handle));
        shared_->emit(JsonLine{"gpu_pool_unresolved"}
                          .number("capture_generation", generation)
                          .add("cause", "known_frame_gpu_use_unproven"));
    }

    void open_failed(Handle handle, const Refusal& original, JsonLine& line, steady_clock::time_point opened_at,
                     bool unproven) {
        const bool blocked = watchdog_->stalled();
        const std::string detail = handle.decoder ? handle.decoder->last_error() : std::string{};
        Refusal refusal = original;
        if (unproven) {
            quarantine_open(std::move(handle), refusal);
        } else if (blocked) {
            abandon(std::move(handle));
        } else if (handle.decoder && !close_and_release(*handle.decoder, handle.generation)) {
            // The cleanup did not finish (it latched a restart): whatever the
            // open's own cause, this is now terminal, never retried.
            shared_->emit(JsonLine{"gpu_pool_unresolved"}
                              .number("capture_generation", handle.generation)
                              .add("cause", "decoder_teardown_unresolved"));
            abandon(std::move(handle));
            refusal = Refusal{GpuRefusal::restart_required, "decoder_teardown_unresolved:" + describe(original)};
        }
        watchdog_->set_limit(shared_->config.timing.call_limit);
        shared_->emit(line.add("result", "refused")
                          .add("cause", describe(refusal))
                          .add("detail", detail)
                          .number("open_ms", milliseconds_since(opened_at)));
        std::deque<Unit> dropped;
        {
            const std::lock_guard lock{shared_->mutex};
            // A stalled open is the watchdog's fault, counted and published
            // with its cause; what the late call returned is only recorded.
            // Asked again here: the stall may have come from the cleanup above.
            if (shared_->stop.stop_requested() || watchdog_->stalled()) {
                return;
            }
            shared_->report.last_refusal = describe(refusal);
            ++shared_->report.faults;
            if (!transient(refusal)) {
                shared_->stop_path_locked(error_code_of(refusal), describe(refusal));
            } else {
                // §8: the waiting AUs are dropped and counted, and one
                // recovery keyframe is asked for.
                shared_->report.lost_fault += shared_->intake.size();
                dropped.swap(shared_->intake);
                shared_->intake_bytes = 0;
                shared_->loss_locked();
                if (++fault_streak_ >= shared_->config.fault_attempts) {
                    shared_->stop_path_locked(ErrorCode::channel_decode_failed, describe(refusal));
                }
            }
        }
    }

    // One pass over the running handle. True when anything happened.
    bool service() {
        if (watchdog_->stalled()) {
            return false;
        }
        Handle& handle = *handle_;
        StatefulDecoder& device = *handle.decoder;
        bool progressed = false;
        const auto device_fault = [&](const char* what) {
            fault(Refusal{GpuRefusal::generation_faulted, std::string{what} + ':' + device.last_error()});
            return true;
        };
        bool error = false;
        for (Io io = device.dequeue_output(error); io != Io::again; io = device.dequeue_output(error)) {
            if (io == Io::failed || error) {
                return device_fault(error ? "decoder_error:output_buffer" : "decoder_error");
            }
            progressed = true;
            if (handle.drain) {
                if (auto cause = handle.drain->output_returned(Clock::now())) {
                    return device_fault(cause->c_str());
                }
            }
        }
        v4l2::Event event;
        for (Io io = device.dequeue_event(event); io != Io::again; io = device.dequeue_event(event)) {
            if (io == Io::failed) {
                return device_fault("decoder_error");
            }
            progressed = true;
            if (event.source_change) {
                const auto refused = handle.open->source_change();
                if (refused && refused->cause == "pool_replaced") {
                    fault(*refused, &ZeroCopyReport::lost_stream_change); // permanent for this probe
                } else {
                    fault(Refusal{GpuRefusal::generation_faulted, "source_change"},
                          &ZeroCopyReport::lost_stream_change);
                }
                return true;
            }
            if (event.end_of_stream && handle.drain) {
                handle.drain->eos_event(Clock::now());
            }
        }
        v4l2::Dequeued picture;
        for (Io io = device.dequeue_capture(picture); io != Io::again; io = device.dequeue_capture(picture)) {
            if (io == Io::failed) {
                return device_fault("decoder_error");
            }
            progressed = true;
            if (picture.offsets_moved) {
                fault(Refusal{GpuRefusal::layout_unqualified, "pool_check:plane_offsets_moved"});
                return true;
            }
            if (picture.bytesused == 0) {
                if (handle.drain) {
                    if (auto cause = handle.drain->empty_capture(picture.last, Clock::now())) {
                        return device_fault(cause->c_str());
                    }
                }
                if (!picture.last && device.queue_capture(picture.index) != Io::ok) {
                    return device_fault("decoder_error");
                }
                continue;
            }
            if (picture.error) {
                return device_fault("decoder_error:capture_buffer");
            }
            const auto found = handle.in_flight.find(picture.timestamp);
            const auto identity = device.recorded(picture.index);
            const CaptureEvent captured{picture.index, identity.value_or(BufferIdentity{}), picture.bytesused,
                                        picture.last, false,
                                        found != handle.in_flight.end()
                                            ? std::optional<std::uint64_t>{picture.timestamp}
                                            : std::nullopt};
            if (!handle.open->may_publish(captured)) {
                return device_fault("unmatched_output");
            }
            if (handle.drain) {
                if (auto cause = handle.drain->picture(captured.matched_input, picture.last, Clock::now())) {
                    return device_fault(cause->c_str());
                }
            }
            const Meta meta = found->second;
            handle.in_flight.erase(found);
            if (!publish(handle, picture.index, meta)) {
                return true;
            }
        }
        if (!handle.drain && !feed(progressed)) {
            return true;
        }
        if (handle.drain) {
            // An end of stream accepted while a change drains still bounds it.
            const std::lock_guard lock{shared_->mutex};
            if (shared_->eos_requested && shared_->eos_deadline < *handle.drain_deadline) {
                handle.drain_deadline = shared_->eos_deadline;
            }
        }
        handle.pool->poll();
        if (handle.backend->failed()) {
            return device_fault("decoder_error:requeue");
        }
        if (auto faulted = handle.pool->fault()) {
            fault(*faulted);
            return true;
        }
        const auto now = steady_clock::now();
        if (!handle.in_flight.empty()
            && now - handle.in_flight.begin()->second.accepted >= shared_->config.timing.retention) {
            fault(Refusal{GpuRefusal::generation_faulted, "retention_expired"}, &ZeroCopyReport::lost_retention);
            return true;
        }
        if (handle.drain) {
            progressed = finish_drain() || progressed;
        } else if (handle.drain_deadline && Clock::now() >= *handle.drain_deadline) {
            expire_unqueued_drain();
            progressed = true;
        }
        return progressed;
    }

    // Moves accepted AUs onto the decoder; starts a drain for a changed
    // configuration or the end of the stream. False after a fault.
    bool feed(bool& progressed) {
        Handle& handle = *handle_;
        StatefulDecoder& device = *handle.decoder;
        for (;;) {
            Unit* unit = nullptr;
            bool ending = false;
            Clock::time_point eos_deadline{};
            {
                const std::lock_guard lock{shared_->mutex};
                if (!shared_->intake.empty()) {
                    unit = &shared_->intake.front();
                }
                ending = shared_->eos_requested;
                eos_deadline = shared_->eos_deadline;
            }
            // §8: a changed configuration detected before submission. Nothing
            // from the changed AU on reaches this handle.
            const bool change = unit != nullptr && changes_configuration(*unit, handle.parameter_sets);
            // #316: one rule for every unit, before the change branch can drain
            // the handle for a unit that no handle could decode.
            if (unit != nullptr && !admit(handle, *unit, change)) {
                if (stopping()) {
                    return false;
                }
                progressed = true;
                continue;
            }
            // The drain's budget runs from the request, including any wait for
            // OUTPUT buffers before the flush can be queued: for the end of the
            // stream from end_of_stream() itself, for a change from here.
            if (change && !handle.drain_deadline) {
                handle.drain_deadline = Clock::now() + shared_->config.timing.drain_deadline;
            }
            if (ending && (!handle.drain_deadline || eos_deadline < *handle.drain_deadline)) {
                handle.drain_deadline = eos_deadline;
            }
            if (change || (ending && unit == nullptr)) {
                if (!start_drain(change)) {
                    return true;
                }
                progressed = true;
                return handle_.has_value();
            }
            if (unit == nullptr) {
                return true;
            }
            if (!device.output_free()) {
                return true;
            }
            const std::uint64_t id = handle.next_id;
            const Io io = device.queue_output(unit->data, id);
            if (io == Io::again) {
                return true;
            }
            if (io == Io::failed) {
                fault(Refusal{GpuRefusal::generation_faulted, "decoder_error:" + device.last_error()});
                return false;
            }
            ++handle.next_id;
            progressed = true;
            if (unit->info.has_picture && !unit->info.random_access) {
                unknown_set_episodes_ = 0; // decoding went on past an entry point
            }
            const std::lock_guard lock{shared_->mutex};
            if (unit->info.has_picture) {
                handle.in_flight.emplace(
                    id, Meta{unit->frame, unit->sequence, unit->timestamp_ns, handle.colour, unit->accepted, now_ns()});
            }
            shared_->intake_bytes -= unit->data.size();
            shared_->intake.pop_front();
        }
    }

    // #316: a slice naming a PPS the handle that would decode it lacks (or one
    // whose SPS it lacks) must not reach the decoder, which would use whatever
    // it holds under that ID, or nothing. That handle is this one, or for a
    // unit that changes the configuration the one reopened from the unit's own
    // sets: never sets only a retired handle knew. Such a unit is dropped and
    // the stream recovers as from a lost unit: everything up to the next entry
    // point (a self-configuring IDR) is dropped too, and the caller is told to
    // resume at one unless such an entry is already queued. False when the
    // front unit was dropped (it is gone from the intake).
    bool admit(Handle& handle, const Unit& unit, bool change) {
        const auto codec = shared_->config.caps.codec;
        const std::set<std::uint32_t> reopened =
            change ? usable_pps(codec, unit.info.parameter_sets) : std::set<std::uint32_t>{};
        const auto& decodable = change ? reopened : handle.decodable_pps;
        const auto unknown = std::find_if(unit.info.slice_pps.begin(), unit.info.slice_pps.end(),
                                          [&decodable](std::uint32_t id) { return decodable.count(id) == 0; });
        const bool entry = eligible(unit, codec);
        if (unknown == unit.info.slice_pps.end() && (!handle.awaiting_entry || entry)) {
            handle.awaiting_entry = handle.awaiting_entry && !entry;
            return true;
        }
        const bool episode = unknown != unit.info.slice_pps.end() && !handle.awaiting_entry;
        if (episode) {
            handle.awaiting_entry = true;
            ++unknown_set_episodes_;
            // One line per episode: the next needs a new entry point first.
            shared_->emit(JsonLine{"gpu_access_unit_dropped"}
                              .add("cause", "unknown_parameter_set")
                              .number("pps", *unknown)
                              .number("capture_generation", handle.generation)
                              .number("episode", unknown_set_episodes_));
        }
        {
            const std::lock_guard lock{shared_->mutex};
            shared_->intake_bytes -= unit.data.size();
            shared_->intake.pop_front(); // `unit` is gone from here on
            ++shared_->report.lost_unknown_parameter_set;
            if (episode) {
                shared_->report.last_refusal =
                    describe(Refusal{GpuRefusal::codec_unsupported, "access_unit:unknown_parameter_set"});
                // An entry submitted behind the dropped unit already recovers
                // the stream: submit() cleared need_entry for it, and nothing
                // refused since then left a gap behind it.
                const bool recovery_queued =
                    std::any_of(shared_->intake.begin(), shared_->intake.end(),
                                [codec](const Unit& queued) { return eligible(queued, codec); });
                if (recovery_queued && !shared_->need_entry) {
                    shared_->loss_notice = true;
                    shared_->changed.notify_all();
                } else {
                    shared_->loss_locked();
                }
            }
        }
        if (episode && unknown_set_episodes_ >= kUnknownSetEpisodes) {
            // Every recovery since the last decoded inter picture ran into an
            // unknown set again: the stream does not carry what it uses.
            shared_->stop_path(Refusal{GpuRefusal::codec_unsupported, "access_unit:unknown_parameter_set"});
        }
        return false;
    }

    // Queues the flush buffer and arms the drain. False while no OUTPUT slot
    // takes it yet (retried on the next pass, within the drain deadline).
    bool start_drain(bool for_change) {
        Handle& handle = *handle_;
        if (!handle.decoder->output_free()) {
            return false;
        }
        const Io io = handle.decoder->queue_output({}, kFlushId);
        if (io == Io::again) {
            return false;
        }
        if (io == Io::failed) {
            fault(Refusal{GpuRefusal::generation_faulted, "decoder_error:" + handle.decoder->last_error()});
            return true;
        }
        std::vector<std::uint64_t> expected;
        expected.reserve(handle.in_flight.size());
        for (const auto& [id, meta] : handle.in_flight) {
            expected.push_back(id);
        }
        handle.drain.emplace(std::move(expected), handle.decoder->outputs_queued(),
                             shared_->config.timing.drain_idle, Clock::now());
        handle.drain_for_change = for_change;
        return true;
    }

    bool finish_drain() {
        Handle& handle = *handle_;
        const auto now = Clock::now();
        // A completion observed past the deadline is no completion.
        const bool expired = now >= *handle.drain_deadline;
        const DrainBasis basis = expired ? DrainBasis::none : handle.drain->complete(now);
        if (basis == DrainBasis::none && !expired) {
            return false;
        }
        end_drain(basis, handle.drain_for_change, handle.drain->outputs_outstanding(), handle.drain->longest_gap(),
                  0);
        return true;
    }

    // The deadline passed before the flush could even be queued. At the end of
    // the stream the AUs still waiting for an OUTPUT buffer are lost with it.
    void expire_unqueued_drain() {
        Handle& handle = *handle_;
        bool change = false;
        std::size_t unsent = 0;
        std::deque<Unit> dropped;
        {
            const std::lock_guard lock{shared_->mutex};
            change = !shared_->intake.empty()
                && changes_configuration(shared_->intake.front(), handle.parameter_sets);
            if (!change) {
                unsent = shared_->intake.size();
                dropped.swap(shared_->intake);
                shared_->intake_bytes = 0;
            }
        }
        end_drain(DrainBasis::none, change, handle.decoder->outputs_queued(), std::chrono::microseconds{0}, unsent);
    }

    void end_drain(DrainBasis basis, bool change, std::uint32_t outputs_outstanding,
                   std::chrono::microseconds longest_gap, std::size_t unsent) {
        Handle& handle = *handle_;
        const std::size_t lost = handle.in_flight.size() + unsent;
        shared_->emit(JsonLine{"gpu_drain"}
                          .add("reason", change ? "stream_change" : "end_of_stream")
                          .add("drain_basis", drain_basis_name(basis))
                          .add("result", basis == DrainBasis::none ? "drain_incomplete" : "complete")
                          .number("pictures_missing", lost)
                          .number("outputs_outstanding", outputs_outstanding)
                          .number("longest_gap_us", longest_gap.count()));
        Handle finished = std::move(handle);
        handle_.reset();
        {
            const std::lock_guard lock{shared_->mutex};
            (change ? shared_->report.lost_stream_change : shared_->report.lost_eos) += lost;
            shared_->report.end_drain_basis = basis;
            if (lost != 0 || basis == DrainBasis::none) {
                shared_->report.last_refusal = "drain_incomplete";
                shared_->loss_notice = true;
            }
        }
        if (basis == DrainBasis::none) {
            // An incomplete drain leaves the handle's state unknown: fault it.
            static_cast<void>(shared_->runtime.state->report_fault(
                finished.generation, Refusal{GpuRefusal::generation_faulted, "drain_incomplete"}));
            finished.pool->fault_generation(Refusal{GpuRefusal::generation_faulted, "drain_incomplete"});
        }
        finished.in_flight.clear();
        retire(std::move(finished));
        if (!change) {
            const std::lock_guard lock{shared_->mutex};
            shared_->drained = true;
            shared_->changed.notify_all();
        }
    }

    // False after a fault.
    bool publish(Handle& handle, std::uint32_t index, const Meta& meta) {
        const std::uint64_t decoded_ns = now_ns();
        const auto& caps = shared_->config.caps;
        std::optional<ZeroCopyPicture> picture{ZeroCopyPicture{
            meta.frame, meta.sequence, meta.timestamp_ns, static_cast<std::uint16_t>(handle.sequence.visible.width),
            static_cast<std::uint16_t>(handle.sequence.visible.height), caps.fps, shared_->stream_id,
            handle.generation, meta.submitted_ns, decoded_ns, nullptr}};
        if (shared_->config.on_decoded) {
            shared_->config.on_decoded(*picture);
        }
        std::optional<ZeroCopyPicture> pending;
        {
            const std::lock_guard lock{shared_->mutex};
            pending = shared_->mailbox.take();
            shared_->report.superseded += pending ? 1U : 0U;
        }
        shared_->dropped(pending, "superseded", "session_mailbox"); // §6: back before a credit is spent
        auto acquired = handle.pool->acquire(
            FrameIdentity{shared_->stream_id, handle.generation, index, meta.frame, meta.sequence, meta.timestamp_ns},
            meta.colour);
        if (auto* refused = std::get_if<Refusal>(&acquired)) {
            if (refused->code == GpuRefusal::credits_exhausted) {
                shared_->dropped(picture, "dropped", "credits_exhausted");
                const std::lock_guard lock{shared_->mutex};
                ++shared_->report.dropped_credits;
                return true;
            }
            shared_->dropped(picture, "dropped", "pool_fault");
            const auto cause = handle.pool->fault();
            fault(cause ? *cause : *refused);
            return false;
        }
        auto slot = std::make_shared<PictureSlot>(std::move(std::get<FrameLease>(acquired)));
        // A call inside acquire() may have returned only after the watchdog
        // gave the path up: nothing is published from then on.
        const bool blocked = watchdog_->stalled();
        std::optional<ZeroCopyPicture> displaced;
        {
            const std::lock_guard lock{shared_->mutex};
            if (!blocked && !shared_->terminal) {
                ZeroCopyPicture published = *picture;
                published.slot = slot;
                displaced = shared_->mailbox.publish(std::move(published));
                shared_->report.superseded += displaced ? 1U : 0U;
                ++shared_->report.pictures_published;
                shared_->changed.notify_all();
                fault_streak_ = 0;
                picture.reset();
            }
        }
        shared_->dropped(displaced, "superseded", "session_mailbox");
        if (!picture) {
            return true;
        }
        // The late lease goes back unused to a pool that requeues nothing.
        handle.pool->fault_generation(Refusal{GpuRefusal::restart_required, "path_stopped"});
        shared_->dropped(picture, "dropped", "path_stopped");
        return false;
    }

    static void idle(bool progressed) {
        if (!progressed) {
            std::this_thread::sleep_for(std::chrono::microseconds{500});
        }
    }

    void shut_down() {
        drop_mailbox();
        if (handle_) {
            count_lost(*handle_, &ZeroCopyReport::lost_close);
            abandon_or_retire_current_for_close();
        }
        std::deque<Unit> dropped;
        {
            const std::lock_guard lock{shared_->mutex};
            shared_->report.lost_close += shared_->intake.size();
            dropped.swap(shared_->intake);
            shared_->intake_bytes = 0;
            shared_->stop_acknowledged = true;
            shared_->changed.notify_all();
        }
        // §9: the presenter detaches on its own thread; every retired pool has
        // its teardown deadline.
        while (!retiring_.empty()) {
            if (!retire_tick()) {
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
        if (!watchdog_->stalled()) {
            const CallWatchdog::Scope scope{*watchdog_, "checker_release"};
            shared_->runtime.checker->release_thread();
        }
        {
            const std::lock_guard lock{shared_->mutex};
            shared_->finished = true;
            shared_->changed.notify_all();
        }
    }

    void abandon_or_retire_current_for_close() {
        Handle handle = std::move(*handle_);
        handle_.reset();
        handle.in_flight.clear();
        retire(std::move(handle));
    }

    // Beyond the decoder's minimum: the presenter's credits and one buffer in
    // flight between dequeue and publication (§6).
    static constexpr std::uint32_t kCaptureExtra = kPresenterCredits + 1;

    const std::shared_ptr<Shared> shared_;
    std::shared_ptr<CallWatchdog> watchdog_;
    std::shared_ptr<V4l2Device> device_;
    std::optional<Handle> handle_;
    unsigned unknown_set_episodes_{}; // #316, over handles: see admit()
    std::vector<Retiring> retiring_;
    unsigned fault_streak_{};
};

ZeroCopySession::ZeroCopySession(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}

core::Result<std::unique_ptr<ZeroCopySession>> ZeroCopySession::open(ZeroCopyRuntime runtime, ZeroCopyConfig config,
                                                                    Refusal* refused) {
    if (!runtime.state) {
        runtime.state = GpuPathState::process();
    }
    if (!runtime.fences) {
        runtime.fences = make_sync_file_probe();
    }
    if (!runtime.allowlist) {
        runtime.allowlist = std::shared_ptr<const LayoutAllowlist>(std::shared_ptr<void>{}, &LayoutAllowlist::shipped());
    }
    if (auto refusal = check_zero_copy(runtime, config.caps)) {
        if (refused != nullptr) {
            *refused = *refusal;
        }
        return Error{error_code_of(*refusal)};
    }
    if (config.output_buffers == 0 || config.output_buffer_bytes == 0 || config.intake_bytes == 0
        || config.fault_attempts == 0) {
        return Error{ErrorCode::invalid_argument};
    }
    if (runtime.prewarm) {
        runtime.device = runtime.prewarm;
    }
    auto shared = std::make_shared<Shared>();
    shared->runtime = std::move(runtime);
    shared->config = std::move(config);
    shared->stream_id = next_stream_id();
    std::unique_ptr<ZeroCopySession> session{new ZeroCopySession{shared}};
    session->thread_ = std::thread{[shared] { Owner{shared}.run(); }};
    return session;
}

ZeroCopySession::~ZeroCopySession() { close(); }

core::Result<void> ZeroCopySession::submit(const ipc::VideoAccessUnit& unit) {
    const auto codec = shared_->config.caps.codec;
    const std::lock_guard lock{shared_->mutex};
    // Read on a copy: the unit's parameter sets reach the session's context only
    // if the unit is accepted, below. A refused one is never seen by the decoder.
    SliceContext staged = shared_->slice_context;
    AccessUnitInfo info = inspect_access_unit(codec, unit.payload, &staged);
    if (shared_->closed || shared_->eos_requested) {
        return Error{ErrorCode::invalid_argument};
    }
    if (shared_->terminal) {
        return Error{*shared_->terminal};
    }
    if (unit.payload.empty() || (shared_->last_timestamp && unit.timestamp_ns <= *shared_->last_timestamp)) {
        return Error{ErrorCode::invalid_argument};
    }
    std::optional<Refusal> unsupported;
    if (info.error) {
        unsupported = Refusal{GpuRefusal::codec_unsupported, *info.error};
    } else if (info.framing != PictureFraming::whole) {
        // §8 "Decoder input mode": one decoder buffer is one whole picture. A
        // split or doubled picture would decode wrong with no error flag, so
        // the stream stops here; nothing of this unit reaches the decoder.
        // (Slices in any order are fine: only a unit with no slice at
        // macroblock 0, or with a second picture, gets here.)
        unsupported = Refusal{GpuRefusal::codec_unsupported,
                              info.framing == PictureFraming::continuation ? "access_unit:split_picture"
                                                                           : "access_unit:several_pictures"};
    } else if (info.sequence) {
        const auto& sequence = *info.sequence;
        const auto colour = resolve_colour(sequence.colour, sequence.visible.height);
        if (sequence.bit_depth != 8) {
            unsupported = Refusal{GpuRefusal::codec_unsupported, "bit_depth"};
        } else if (colour.refusal) {
            unsupported = colour.refusal;
        } else if (sequence.visible.x != 0 || sequence.visible.y != 0) {
            unsupported = Refusal{GpuRefusal::crop_unsupported, "crop_origin"};
        } else if (sequence.visible.width != shared_->config.caps.width
                   || sequence.visible.height != shared_->config.caps.height) {
            return Error{ErrorCode::channel_caps_unsupported};
        }
    }
    if (unsupported) {
        shared_->stop_path_locked(error_code_of(*unsupported), describe(*unsupported));
        return Error{error_code_of(*unsupported)};
    }
    Unit accepted{unit.frame, unit.sequence, unit.timestamp_ns, {}, std::move(info), steady_clock::now()};
    const bool entry = eligible(accepted, codec);
    if (shared_->need_entry && !entry) {
        if (accepted.info.random_access && accepted.info.has_sps && accepted.info.has_pps
            && !accepted.info.references_resolved) {
            shared_->report.last_refusal =
                describe(Refusal{GpuRefusal::layout_unqualified, "not_entry_point:unresolved_parameter_sets"});
        }
        shared_->intake_gap = true;
        ++shared_->report.discarded_awaiting_idr;
        shared_->report.awaiting_idr = true;
        return Error{ErrorCode::ipc_consumer_rejected};
    }
    // §7 atomic intake: a refusal consumes no timestamp and no bytes.
    if (unit.payload.size() > shared_->config.intake_bytes - shared_->intake_bytes) {
        return Error{ErrorCode::ipc_queue_full};
    }
    accepted.data = unit.payload;
    shared_->intake_bytes += accepted.data.size();
    shared_->intake.push_back(std::move(accepted));
    shared_->slice_context = std::move(staged);
    shared_->last_timestamp = unit.timestamp_ns;
    if (entry) {
        shared_->intake_gap = false;
        shared_->need_entry = false;
        shared_->report.awaiting_idr = false;
    }
    shared_->changed.notify_all();
    return {};
}

core::Result<void> ZeroCopySession::end_of_stream() {
    const std::lock_guard lock{shared_->mutex};
    if (shared_->closed) {
        return Error{ErrorCode::invalid_argument};
    }
    if (!shared_->eos_requested) {
        const auto deadline = Clock::now() + shared_->config.timing.drain_deadline;
        if (shared_->runtime.prewarm) {
            // Wake the owner to use the absolute EOS deadline. Further
            // cancellation will signal the replacement token.
            auto waiting = std::exchange(shared_->prewarm_wait_changed, std::stop_source{});
            waiting.request_stop();
        }
        shared_->eos_requested = true;
        shared_->eos_deadline = deadline;
    }
    shared_->changed.notify_all();
    return {};
}

core::Result<std::size_t> ZeroCopySession::pump(core::Milliseconds wait) {
    std::optional<ZeroCopyPicture> picture;
    {
        std::unique_lock lock{shared_->mutex};
        if (shared_->closed) {
            return Error{ErrorCode::invalid_argument};
        }
        shared_->changed.wait_for(lock, std::chrono::milliseconds{wait.count}, [this] {
            return shared_->mailbox.pending() || shared_->loss_notice || shared_->terminal || shared_->drained;
        });
        // A terminal state takes precedence over a pending picture: the owner
        // withdraws that.
        if (shared_->terminal) {
            return Error{*shared_->terminal};
        }
        picture = shared_->mailbox.take();
        if (!picture) {
            if (std::exchange(shared_->loss_notice, false)) {
                return Error{ErrorCode::ipc_consumer_rejected};
            }
            return std::size_t{0};
        }
        ++shared_->report.pictures_delivered;
    }
    if (shared_->config.on_picture) {
        shared_->config.on_picture(*picture);
    }
    return std::size_t{1};
}

ZeroCopyReport ZeroCopySession::report() const {
    std::shared_ptr<CapturePool> pool;
    ZeroCopyReport report;
    {
        const std::lock_guard lock{shared_->mutex};
        report = shared_->report;
        pool = shared_->pool.lock();
    }
    if (pool) {
        report.pool = pool->counters();
    }
    return report;
}

bool ZeroCopySession::drained() const {
    const std::lock_guard lock{shared_->mutex};
    return shared_->drained;
}

void ZeroCopySession::close() noexcept {
    std::optional<ZeroCopyPicture> pending;
    bool finished = false;
    bool acknowledged = false;
    {
        std::unique_lock lock{shared_->mutex};
        if (shared_->closed) {
            return;
        }
        shared_->closed = true;
        shared_->stop.request_stop();
        shared_->prewarm_wait_changed.request_stop();
        pending = shared_->mailbox.take();
        shared_->changed.notify_all();
        lock.unlock();
        shared_->dropped(pending, "dropped", "closed"); // returned before the teardown is waited for
        lock.lock();
        const auto teardown = shared_->config.timing.teardown;
        acknowledged = shared_->changed.wait_for(lock, teardown,
                                                 [this] { return shared_->stop_acknowledged || shared_->finished; });
        // A presenter may still hold leases: give a free teardown a moment,
        // then let the owner finish on its own.
        finished = shared_->changed.wait_for(lock, std::chrono::milliseconds{acknowledged ? 50 : 0},
                                             [this] { return shared_->finished; });
    }
    if (finished) {
        thread_.join();
        return;
    }
    if (!acknowledged) {
        // The owner is stuck in a backend call (§9).
        shared_->runtime.state->teardown_overdue();
        const std::lock_guard lock{shared_->mutex};
        shared_->stop_path_locked(ErrorCode::restart_required,
                                  describe(Refusal{GpuRefusal::restart_required, "teardown_overdue"}));
    }
    const auto shared = shared_;
    shared_->runtime.state->adopt(std::move(thread_), [shared](std::chrono::steady_clock::time_point deadline) {
        std::unique_lock lock{shared->mutex};
        return shared->changed.wait_until(lock, deadline, [&shared] { return shared->finished; });
    });
}

} // namespace aa::consumer::gpu
