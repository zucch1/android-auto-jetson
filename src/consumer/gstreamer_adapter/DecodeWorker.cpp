// SPDX-License-Identifier: GPL-3.0-or-later
#include "DecodeWorker.hpp"

#include "DecodeSessionState.hpp"
#ifdef AA_DECODE_HELPER_TEST_CLOCK
#include "DecodeTestAccess.hpp"
#endif

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <utility>

namespace aa::consumer {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto kColdStart = 20s;
constexpr auto kWatchdog = 500ms;
constexpr auto kTeardown = 1s;
constexpr auto kPullSlice = 20ms;

// A timed-out or closing backend keeps its resources until its owner finishes
// teardown. Refuse replacement only while a quarantined owner is still live.
std::mutex quarantine_mutex;
struct QuarantineEntry final {
    Clock::time_point stopped_at{};
    QuarantineEntry* next{};
};
QuarantineEntry* quarantine_stops{};

enum class Operation { submit, eos, pump };

struct Request final {
    Operation operation;
    ipc::VideoAccessUnit unit{};
    std::size_t payload_size{};
    core::Milliseconds wait{};
    Clock::time_point submitted_at{};
    Clock::time_point started_at{};
    Clock::time_point deadline{};
};

struct Output final {
    DecodedFrame frame;
    std::optional<DecodeCompletion> completion;
};

struct Reply final {
    std::optional<Error> error{};
    std::optional<Output> output{};
    bool drained{};
};

} // namespace

struct DecodeHelper::Worker::State final {
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<Request> request;
    std::optional<Reply> reply;
    DecodeReport report{};
    std::optional<Error> open_error;
    Clock::time_point open_deadline{};
    Clock::duration cold_remaining{};
    std::optional<Error> fault;
    std::optional<Clock::time_point> stop_at;
    bool warm{};
    bool ready{};
    bool finished{};
    // The owner holds this entry until it releases the backend.
    QuarantineEntry quarantine_entry{};
    bool caps_saved{};
    std::uint64_t accepted{};
    std::uint64_t claimed{};
    std::uint64_t delivered{};
    // Used exclusively by the pump caller, including reentrant calls.
    bool pumping{};
#ifdef AA_DECODE_HELPER_TEST_CLOCK
    DecodeWorkerTestHooks hooks{};
#endif

    [[nodiscard]] Clock::time_point now() const {
#ifdef AA_DECODE_HELPER_TEST_CLOCK
        if (hooks.clock) { return hooks.clock(); }
#endif
        return Clock::now();
    }

    template <class Predicate>
    bool wait_until(std::unique_lock<std::mutex>& lock, Clock::time_point deadline,
                    Predicate done) {
#ifdef AA_DECODE_HELPER_TEST_CLOCK
        if (hooks.clock) {
            while (!done() && now() < deadline) {
                changed.wait_for(lock, 5ms);
            }
            return done();
        }
#endif
        return changed.wait_until(lock, deadline, done);
    }

    void stop() noexcept {
        if (!stop_at) {
            stop_at = Clock::now();
            if (!finished) {
                std::lock_guard lock{quarantine_mutex};
                quarantine_entry = {*stop_at, quarantine_stops};
                quarantine_stops = &quarantine_entry;
            }
        }
        request.reset();
        changed.notify_all();
    }

    void time_out() noexcept {
        fault = Error{ErrorCode::channel_decode_timeout};
        stop();
    }

    void finish() noexcept {
        if (stop_at) {
            std::lock_guard lock{quarantine_mutex};
            auto** entry = &quarantine_stops;
            while (*entry && *entry != &quarantine_entry) { entry = &(*entry)->next; }
            if (*entry) { *entry = quarantine_entry.next; }
        }
        finished = true;
        changed.notify_all();
    }

    [[nodiscard]] core::Result<Reply> call(Request next) {
        std::unique_lock lock{mutex};
        if (fault) { return *fault; }
        if (stop_at) { return Error{ErrorCode::invalid_argument}; }
        next.started_at = now();
        const Clock::duration minimum = kWatchdog;
        next.deadline = next.started_at + (warm ? minimum : std::max(minimum, cold_remaining));
        const auto deadline = next.deadline;
        const auto operation = next.operation;
        request = std::move(next);
        changed.notify_all();
        if (!wait_until(lock, deadline, [&] { return reply || stop_at; })) {
            time_out();
        }
        if (fault) { return *fault; }
        // Without a reply the wait ended on stop_at. An optimized GCC 13 build
        // needs the plain check to see that *reply is set below.
        if (!reply || (stop_at && operation != Operation::submit)) {
            reply.reset();
            return Error{ErrorCode::cancelled};
        }
        Reply result = std::move(*reply);
        reply.reset();
        return result;
    }

    void update_counters(const DecodeReport& backend) {
        report.frames_unmatched = backend.frames_unmatched;
        report.frames_lost_retention = backend.frames_lost_retention;
        report.frames_lost_capacity = backend.frames_lost_capacity;
        report.frames_lost_eos = backend.frames_lost_eos;
        report.frames_discarded_awaiting_idr = backend.frames_discarded_awaiting_idr;
        report.awaiting_idr = backend.awaiting_idr;
        report.decoder_dpb = backend.decoder_dpb;
        report.upload_error_detail = backend.upload_error_detail;
        report.upload_colour_disagreement = backend.upload_colour_disagreement;
        if (!caps_saved && !backend.negotiated_caps.empty()) {
            report.negotiated_caps = backend.negotiated_caps;
            caps_saved = true;
        }
    }

    void copy_counters(DecodeReport& result) noexcept {
        if (!report.negotiated_caps.empty()) {
            result.negotiated_caps.swap(report.negotiated_caps);
        }
        result.frames_unmatched = report.frames_unmatched;
        result.frames_lost_retention = report.frames_lost_retention;
        result.frames_lost_capacity = report.frames_lost_capacity;
        result.frames_lost_eos = report.frames_lost_eos;
        result.frames_discarded_awaiting_idr = report.frames_discarded_awaiting_idr;
        result.awaiting_idr = report.awaiting_idr;
        result.decoder_dpb = report.decoder_dpb;
        result.upload_error_detail = report.upload_error_detail;
        result.upload_colour_disagreement = report.upload_colour_disagreement;
        result.frames_delivered = delivered;
        if (stop_at) {
            // Includes accepted AUs stranded by a terminal error and any
            // output pulled into a reply that the caller never claimed.
            result.frames_lost_close = accepted - claimed - report.frames_lost_retention
                - report.frames_lost_capacity - report.frames_lost_eos;
        }
        if (stop_at && !finished && Clock::now() - *stop_at >= kTeardown) {
            result.worker_fault = ErrorCode::restart_required;
        } else {
            result.worker_fault = fault ? std::optional{fault->code()} : std::nullopt;
        }
    }

    void run(DecodeConfig config, const OpenBackend& open_backend, bool collect_completion) {
        Reply result;
        std::optional<DecodeCompletion> completion;
        if (collect_completion) {
            config.on_completion = [&](const DecodeCompletion& event) { completion = event; };
        }
        auto opened = open_backend(std::move(config), [&] {
            std::lock_guard lock{mutex};
            if (!stop_at && now() >= open_deadline) { time_out(); }
            return !stop_at;
        });
#ifdef AA_DECODE_HELPER_TEST_CLOCK
        if (hooks.after_open) {
            hooks.after_open(opened ? std::nullopt : std::optional{opened.error().code()});
        }
#endif
        std::unique_lock lock{mutex};
        if (!stop_at && now() >= open_deadline) { time_out(); }
        if (!opened) {
            open_error = opened.error();
            ready = true;
            finish();
            return;
        }
        auto& backend = opened.value();
        backend.move_worker_frames_to([&](DecodedFrame&& frame) {
            result.output = Output{std::move(frame), std::exchange(completion, {})};
        });
        report = backend.take_backend_report();
        cold_remaining = open_deadline - now();
        ready = true;
        changed.notify_all();

        while (!stop_at) {
            changed.wait(lock, [&] { return request || stop_at; });
            if (stop_at) { break; }
            if (now() >= request->deadline) {
                time_out();
                break;
            }
            auto work = std::move(*request);
            request.reset();
            lock.unlock();

            result = {};
            switch (work.operation) {
            case Operation::submit:
#ifdef AA_DECODE_HELPER_TEST_CLOCK
                if (hooks.before_submit) { hooks.before_submit(work.unit); }
#endif
                if (const auto submitted = backend.submit_local(
                        work.unit, work.payload_size, now() - work.submitted_at);
                    !submitted) {
                    result.error = submitted.error();
                }
                break;
            case Operation::eos:
                if (const auto ended = backend.end_of_stream(); !ended) {
                    result.error = ended.error();
                }
                break;
            case Operation::pump:
#ifdef AA_DECODE_HELPER_TEST_CLOCK
                if (hooks.before_pull) { hooks.before_pull(backend, work.wait); }
#endif
                if (const auto pumped = backend.pump_local(work.wait, 1); !pumped) {
                    result.error = pumped.error();
                }
                result.drained = backend.backend_drained();
                break;
            }

            lock.lock();
            if (work.operation == Operation::submit && !result.error) { ++accepted; }
            update_counters(backend.report());
            const auto finished_at = now();
            if (!stop_at && finished_at >= work.deadline) { time_out(); }
            if (!stop_at) {
                if (!warm) {
                    // The wait a pump asked for is idle time, not backend work.
                    const Clock::duration asked = std::chrono::milliseconds{work.wait.count};
                    const auto spent = std::max(Clock::duration::zero(),
                                                finished_at - work.started_at - asked);
                    cold_remaining = std::max(Clock::duration::zero(), cold_remaining - spent);
                }
                warm = warm || result.output.has_value();
                reply = std::move(result);
            }
            changed.notify_all();
        }
        lock.unlock();
        backend.close();
        lock.lock();
        update_counters(backend.report());
        finish();
    }
};

DecodeHelper::Worker::Worker(DecodeConfig& config)
    : on_frame_(std::move(config.on_frame)),
      on_completion_(std::move(config.on_completion)),
      state_(std::make_shared<State>()) {}

DecodeHelper::Worker::~Worker() { close(); }

core::Result<DecodeHelper> DecodeHelper::Worker::open(DecodeConfig config, OpenBackend open_backend
#ifdef AA_DECODE_HELPER_TEST_CLOCK
    , const DecodeWorkerTestHooks* hooks
#endif
) {
    {
        std::lock_guard lock{quarantine_mutex};
        const auto now = Clock::now();
        for (auto* entry = quarantine_stops; entry; entry = entry->next) {
            if (now - entry->stopped_at >= kTeardown) {
                return Error{ErrorCode::restart_required};
            }
        }
        if (quarantine_stops) { return Error{ErrorCode::channel_decode_quarantined}; }
    }

    auto worker = std::unique_ptr<Worker>(new Worker(config));
    auto state = worker->state_;
#ifdef AA_DECODE_HELPER_TEST_CLOCK
    if (hooks) { state->hooks = *hooks; }
#endif
    state->open_deadline = state->now() + kColdStart;
    // Remove caller callbacks before starting the thread.
    config.on_frame = {};
    config.on_completion = {};
    const bool collect_completion = static_cast<bool>(worker->on_completion_);
    try {
        worker->thread_ = std::thread([state, config = std::move(config),
                                     open_backend = std::move(open_backend),
                                     collect_completion]() mutable {
            try {
                state->run(std::move(config), open_backend, collect_completion);
            } catch (...) {
                std::lock_guard lock{state->mutex};
                if (!state->fault) { state->fault = Error{ErrorCode::channel_decode_failed}; }
                state->stop();
                state->ready = true;
                state->finish();
            }
        });
    } catch (const std::system_error&) {
        return Error{ErrorCode::channel_decode_unavailable};
    }
    {
        std::unique_lock lock{state->mutex};
        if (!state->wait_until(lock, state->open_deadline, [&] { return state->ready; })) {
            state->time_out();
        }
        if (state->fault) {
            if (!state->finished) {
                // Open has exhausted its entire budget. The closing backend
                // and its quarantine now belong to the detached owner.
                worker->thread_.detach();
            }
            return *state->fault;
        }
        if (state->open_error) { return *state->open_error; }
        worker->report_ = std::move(state->report);
    }

    return DecodeHelper{std::move(worker)};
}

core::Result<void> DecodeHelper::Worker::submit(const ipc::VideoAccessUnit& unit) {
    Request request{Operation::submit};
    request.submitted_at = state_->now();
    request.payload_size = unit.payload.size();
    // Cap the handoff copy. The backend still decides the error precedence for
    // an oversized AU using its timestamp, IDR flag and original byte count.
    if (DecodeSessionState::feed_admission_allows({0, request.payload_size})) {
        request.unit = unit;
    } else {
        request.unit.timestamp_ns = unit.timestamp_ns;
        request.unit.idr = unit.idr;
    }
    const auto reply = state_->call(std::move(request));
    static_cast<void>(report());
    if (!reply) { return reply.error(); }
    if (reply.value().error) { return *reply.value().error; }
    return {};
}

core::Result<void> DecodeHelper::Worker::end_of_stream() {
    const auto reply = state_->call(Request{Operation::eos});
    static_cast<void>(report());
    if (!reply) { return reply.error(); }
    if (reply.value().error) { return *reply.value().error; }
    return {};
}

core::Result<std::size_t> DecodeHelper::Worker::pump(core::Milliseconds wait) {
    auto& state = *state_;
    // A nested pump must never overtake the current completion/frame pair.
    if (state.pumping) { return std::size_t{0}; }
    struct PumpScope final {
        bool& pumping;
        ~PumpScope() { pumping = false; }
    };
    state.pumping = true;
    const PumpScope scope{state.pumping};

    const auto started = state.now();
    const auto budget = std::chrono::milliseconds{std::max<std::int64_t>(wait.count, 0)};
    std::size_t delivered = 0;
    for (;;) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(state.now() - started);
        const auto slice = std::clamp(budget - elapsed, 0ms, kPullSlice);
        Request request{Operation::pump};
        request.wait = core::Milliseconds{delivered == 0 ? slice.count() : 0};
        auto result = state.call(std::move(request));
        static_cast<void>(report());
        if (!result) { return result.error(); }
        const auto& reply = result.value();
        if (reply.output) {
#ifdef AA_DECODE_HELPER_TEST_CLOCK
            if (state.hooks.before_publish) { state.hooks.before_publish(); }
#endif
            {
                std::lock_guard lock{state.mutex};
                if (state.stop_at) { return delivered; }
                ++state.claimed;
            }
            const auto& output = *reply.output;
            if (output.completion && on_completion_) { on_completion_(*output.completion); }
            if (on_frame_) { on_frame_(output.frame); }
            {
                std::lock_guard lock{state.mutex};
                ++state.delivered;
                state.copy_counters(report_);
            }
            ++delivered;
            if (closed()) { return delivered; }
        }
        if (reply.error) { return *reply.error; }
        if (reply.drained || (!reply.output &&
            (delivered != 0 || slice == 0ms || elapsed + slice >= budget))) {
            return delivered;
        }
    }
}

void DecodeHelper::Worker::close() noexcept {
    auto& state = *state_;
    std::thread joining;
    {
        std::unique_lock lock{state.mutex};
        if (!thread_.joinable()) { return; }
        state.stop();
        if (state.changed.wait_until(lock, *state.stop_at + kTeardown,
                                     [&] { return state.finished; })) {
            joining = std::move(thread_);
        } else if (thread_.joinable()) {
            // The thread retains the backend and its private callbacks.
            thread_.detach();
        }
    }
    if (joining.joinable()) { joining.join(); }
}

bool DecodeHelper::Worker::closed() const noexcept {
    std::lock_guard lock{state_->mutex};
    return state_->stop_at.has_value();
}

const DecodeReport& DecodeHelper::Worker::report() const noexcept {
    std::lock_guard lock{state_->mutex};
    state_->copy_counters(report_);
    return report_;
}

} // namespace aa::consumer
