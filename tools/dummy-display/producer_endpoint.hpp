// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The telemetry end that zero-copy decode owners and the presenter are given.
// A stalled owner is adopted at close() and may resume after display_main's
// writer, and what its annotator captures, are gone (docs/gpu-video.md §9):
// after disable() returns, nothing they send reaches them.

#include "render_fault_exit.hpp"

#include <aa/display/TelemetryWriter.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace aa::display {

class ProducerEndpoint final {
public:
    explicit ProducerEndpoint(TelemetryWriter& writer) : writer_(&writer) {}

    // Any thread. Never waits on the writer's sink.
    void enqueue(std::string line) {
        with_writer([&line](TelemetryWriter& writer) { static_cast<void>(writer.enqueue(std::move(line))); });
    }
    // Runs `use` with the writer while it may still be used; disable() waits
    // for it.
    template<class Use>
    void with_writer(Use use) {
        const std::lock_guard lock{mutex_};
        if (writer_ != nullptr) {
            use(*writer_);
        } else {
            ++refused_;
        }
    }
    void disable() noexcept {
        const std::lock_guard lock{mutex_};
        writer_ = nullptr;
    }
    // A render fault owes a process restart. Latched without waiting for the
    // writer, and read by the shutdown verdict.
    void require_restart() noexcept { restart_owed_.store(true); }
    [[nodiscard]] bool restart_owed() const noexcept { return restart_owed_.load(); }
    // What arrived after disable().
    [[nodiscard]] std::size_t refused() const {
        const std::lock_guard lock{mutex_};
        return refused_;
    }

private:
    mutable std::mutex mutex_;
    TelemetryWriter* writer_;
    std::size_t refused_{};
    std::atomic<bool> restart_owed_{};
};

// The zero-copy presenter's render fault handler. The restart is latched first:
// the fault may come from the window's teardown, after the event loop returned,
// where asking it to quit does nothing and a teardown that then returns cancels
// the forced exit.
template<class RequestQuit>
[[nodiscard]] std::function<void(std::string_view, std::string_view)> zero_copy_render_fault(
    std::shared_ptr<ProducerEndpoint> producers, RequestQuit request_quit) {
    return [producers = std::move(producers), request_quit](std::string_view code, std::string_view cause) {
        producers->require_restart();
        producers->with_writer(
            [&](TelemetryWriter& writer) { exit_on_render_fault(writer, code, cause, request_quit); });
    };
}

// Ends the zero-copy producers after the display's teardown: waits `budget` for
// retired decode owners, then disables their endpoint. True when the run needs
// a process restart (an owner still running, a render fault, or the decoder
// path already requires one): the log then says so and gets no completion
// record. `State` is consumer::gpu::GpuPathState.
template<class State>
[[nodiscard]] bool settle_decoder_owners(State& state, ProducerEndpoint& producers, TelemetryWriter& telemetry,
                                         std::chrono::milliseconds budget) {
    const std::size_t running = state.join_retired(budget);
    const bool renderer = producers.restart_owed();
    const bool restart = running != 0 || renderer || state.restart_required();
    if (restart) {
        telemetry.set_completion_record({});
        static_cast<void>(telemetry.enqueue(
            "{\"event\":\"display_error\",\"stage\":\"shutdown\",\"code\":\"restart_required\",\"cause\":\""
            + std::string{running != 0 ? "decoder_owner_outstanding"
                          : renderer   ? "renderer_restart_required"
                                       : "gpu_path_restart_required"}
            + "\",\"decoder_owners\":" + std::to_string(running) + "}"));
    }
    producers.disable();
    return restart;
}

// The zero-copy run's exit status, once the video window and the controller are
// torn down: `outcome` of the event loop, or restart-required in place of a
// success.
template<class State>
[[nodiscard]] int zero_copy_verdict(int outcome, State& state, ProducerEndpoint& producers, TelemetryWriter& telemetry,
                                    std::chrono::milliseconds budget) {
    const bool restart = settle_decoder_owners(state, producers, telemetry, budget);
    return restart && outcome == 0 ? kRestartRequiredExit : outcome;
}

// The display's view of the decoder path on each pump turn (review of #366).
// A zero-copy owner that close() left running (a presenter still held a
// lease) has not yet proved its teardown: until it finishes, the path report
// waits, so a live switch away from zero copy stays `applying`. The owner's
// own teardown deadline bounds that; past `bound` the watch latches the
// restart itself. The process restart latch is a restart whenever it trips,
// not only at the next decoder open. Never waits. `State` is
// consumer::gpu::GpuPathState.
enum class DecoderPathTick { report, hold, restart };

template<class State>
class DecoderPathWatch final {
public:
    using Clock = std::chrono::steady_clock;
    DecoderPathWatch(State& state, std::chrono::milliseconds bound) : state_(&state), bound_(bound) {}

    [[nodiscard]] DecoderPathTick tick(Clock::time_point now) {
        if (!cause_.empty()) return DecoderPathTick::restart;
        const std::size_t running = state_->join_retired(std::chrono::milliseconds{0});
        if (state_->restart_required()) {
            cause_ = "gpu_path_restart_required";
            return DecoderPathTick::restart;
        }
        if (running == 0) {
            since_.reset();
            return DecoderPathTick::report;
        }
        if (!since_) since_ = now;
        if (now - *since_ < bound_) return DecoderPathTick::hold;
        state_->teardown_overdue();
        cause_ = "decoder_owner_outstanding";
        return DecoderPathTick::restart;
    }
    // Why the watch asked for a restart; empty before.
    [[nodiscard]] const std::string& cause() const noexcept { return cause_; }

private:
    State* state_;
    std::chrono::milliseconds bound_;
    std::optional<Clock::time_point> since_;
    std::string cause_;
};

} // namespace aa::display
