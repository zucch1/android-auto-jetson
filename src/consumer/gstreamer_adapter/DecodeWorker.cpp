// SPDX-License-Identifier: GPL-3.0-or-later
#include "DecodeWorker.hpp"

#include "DecodeSessionState.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <system_error>

namespace aa::consumer {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto kWatchdog = 500ms;
constexpr auto kTeardown = 1s;
constexpr auto kPullSlice = 20ms;
constexpr std::size_t kFrameBatch = 4;

// A timed-out backend retains its own resources until it returns. Stop
// admitting replacement workers while teardown is outstanding and permanently
// if teardown runs past its deadline. Only process supervision can then reset it.
std::atomic<unsigned> quarantined_workers{};
std::atomic<bool> restart_required{};

enum class Operation { submit, eos, pump };

struct Request final {
    Operation operation;
    ipc::VideoAccessUnit unit{};
    std::size_t payload_size{};
    core::Milliseconds wait{};
    Clock::time_point submitted_at{};
};

struct Output final {
    DecodedFrame frame{};
    std::optional<DecodeCompletion> completion{};
};

struct Reply final {
    std::optional<Error> error{};
    std::array<Output, kFrameBatch> outputs{};
    std::size_t size{};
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
    Clock::time_point open_progress{Clock::now()};
    std::optional<Error> fault;
    std::optional<Clock::time_point> stop_at;
    bool ready{};
    bool finished{};
    bool quarantined{};
    std::uint64_t accepted{};
    std::uint64_t published{};
    // Used exclusively by the pump caller, including reentrant calls.
    bool pumping{};

    void stop() noexcept {
        if (!stop_at) { stop_at = Clock::now(); }
        request.reset();
        reply.reset();
        changed.notify_all();
    }

    void quarantine() noexcept {
        if (!quarantined) {
            quarantined_workers.fetch_add(1);
            quarantined = true;
        }
    }

    void time_out(Clock::time_point started) noexcept {
        quarantine();
        fault = Error{ErrorCode::timeout};
        stop_at = started;
        stop();
    }

    void finish() noexcept {
        if (quarantined) { quarantined_workers.fetch_sub(1); }
        finished = true;
        changed.notify_all();
    }

    [[nodiscard]] core::Result<Reply> call(Request next) {
        std::unique_lock lock{mutex};
        if (fault) { return *fault; }
        if (stop_at) { return Error{ErrorCode::invalid_argument}; }
        request = std::move(next);
        changed.notify_all();
        const auto started = Clock::now();
        if (!changed.wait_until(lock, started + kWatchdog,
                                [&] { return reply || stop_at; })) {
            time_out(started);
        }
        if (fault) { return *fault; }
        if (stop_at) { return Error{ErrorCode::cancelled}; }
        Reply result = std::move(*reply);
        reply.reset();
        return result;
    }

    void copy_report(DecodeReport& result) const {
        result = report;
        result.frames_delivered = published;
        if (stop_at) {
            // Includes frames pulled into a reply but never published, as
            // well as AUs still held by the backend (even on terminal error).
            result.frames_lost_close = accepted - published - report.frames_lost_retention
                - report.frames_lost_capacity - report.frames_lost_eos;
        }
        if (fault) { result.worker_fault = fault->code(); }
    }

    void run(DecodeConfig config, const OpenBackend& open_backend, bool collect_completion) {
        Reply result;
        std::optional<DecodeCompletion> completion;
        if (collect_completion) {
            config.on_completion = [&](const DecodeCompletion& event) { completion = event; };
        }
        auto opened = open_backend(std::move(config), [&] {
            std::lock_guard lock{mutex};
            if (stop_at) { return false; }
            open_progress = Clock::now();
            changed.notify_all();
            return true;
        });
        std::unique_lock lock{mutex};
        if (!opened) {
            open_error = opened.error();
            ready = true;
            finish();
            return;
        }
        auto& backend = opened.value();
        backend.move_worker_frames_to([&](DecodedFrame&& frame) {
            result.outputs[result.size++] = Output{std::move(frame), std::exchange(completion, {})};
        });
        report = backend.report();
        ready = true;
        changed.notify_all();

        while (!stop_at) {
            changed.wait(lock, [&] { return request || stop_at; });
            if (stop_at) { break; }
            auto work = std::move(*request);
            request.reset();
            lock.unlock();

            result = {};
            switch (work.operation) {
            case Operation::submit:
                if (const auto submitted = backend.submit_local(
                        work.unit, work.payload_size, Clock::now() - work.submitted_at);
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
                if (const auto pumped = backend.pump_local(work.wait, kFrameBatch); !pumped) {
                    result.error = pumped.error();
                }
                result.drained = backend.backend_drained();
                break;
            }

            lock.lock();
            if (work.operation == Operation::submit && !result.error) { ++accepted; }
            report = backend.report();
            if (!stop_at) { reply = std::move(result); }
            changed.notify_all();
        }
        lock.unlock();
        backend.close();
        lock.lock();
        report = backend.report();
        finish();
    }
};

DecodeHelper::Worker::Worker(DecodeConfig& config)
    : on_frame_(std::move(config.on_frame)),
      on_completion_(std::move(config.on_completion)),
      state_(std::make_shared<State>()) {}

DecodeHelper::Worker::~Worker() { close(); }

core::Result<DecodeHelper> DecodeHelper::Worker::open(DecodeConfig config, OpenBackend open_backend) {
    const auto quarantined = quarantined_workers.load();
    if (restart_required.load()) { return Error{ErrorCode::restart_required}; }
    if (quarantined != 0) { return Error{ErrorCode::timeout}; }

    auto worker = std::unique_ptr<Worker>(new Worker(config));
    auto state = worker->state_;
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
        while (!state->ready) {
            if (Clock::now() >= state->open_progress + kWatchdog) {
                state->time_out(state->open_progress);
                break;
            }
            state->changed.wait_until(lock, state->open_progress + kWatchdog);
        }
        if (state->fault) {
            lock.unlock();
            worker->close();
            lock.lock();
            return *state->fault;
        }
        if (state->open_error) { return *state->open_error; }
    }

    return DecodeHelper{std::move(worker)};
}

core::Result<void> DecodeHelper::Worker::submit(const ipc::VideoAccessUnit& unit) {
    Request request{Operation::submit};
    request.submitted_at = Clock::now();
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
    if (!reply) { return reply.error(); }
    if (reply.value().error) { return *reply.value().error; }
    return {};
}

core::Result<void> DecodeHelper::Worker::end_of_stream() {
    const auto reply = state_->call(Request{Operation::eos});
    if (!reply) { return reply.error(); }
    if (reply.value().error) { return *reply.value().error; }
    return {};
}

core::Result<std::size_t> DecodeHelper::Worker::pump(core::Milliseconds wait) {
    auto& state = *state_;
    // A callback may drive submit, EOS or close. The outer pump owns its batch
    // until all its callbacks have run, so a nested pump must never overtake it.
    if (state.pumping) { return std::size_t{0}; }
    struct PumpScope final {
        bool& pumping;
        ~PumpScope() { pumping = false; }
    };
    state.pumping = true;
    const PumpScope scope{state.pumping};

    const auto started = Clock::now();
    const auto budget = std::chrono::milliseconds{std::max<std::int64_t>(wait.count, 0)};
    std::size_t delivered = 0;
    for (;;) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
        const auto slice = std::clamp(budget - elapsed, 0ms, kPullSlice);
        Request request{Operation::pump};
        request.wait = core::Milliseconds{delivered == 0 ? slice.count() : 0};
        auto result = state.call(std::move(request));
        if (!result) { return result.error(); }
        auto& reply = result.value();
        for (std::size_t i = 0; i < reply.size; ++i) {
            {
                std::lock_guard lock{state.mutex};
                if (state.stop_at) { return delivered; }
                ++state.published;
            }
            ++delivered;
            const auto& output = reply.outputs[i];
            if (output.completion && on_completion_) { on_completion_(*output.completion); }
            if (on_frame_) { on_frame_(output.frame); }
            // Close may be called by this very callback. Finish this pair and
            // avoid further publication, including another backend request.
            if (closed()) { return delivered; }
        }
        if (reply.error) { return *reply.error; }
        if (reply.drained || (reply.size < kFrameBatch &&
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
            state.quarantine();
            restart_required.store(true);
            state.fault = Error{ErrorCode::restart_required};
            // State, the backend and its private callbacks remain owned by
            // the thread. No detached work can reference the caller or Worker.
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
    state_->copy_report(report_);
    return report_;
}

} // namespace aa::consumer
