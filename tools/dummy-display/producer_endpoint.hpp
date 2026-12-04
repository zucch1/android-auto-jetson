// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The telemetry end that zero-copy decode owners and the presenter are given.
// A stalled owner is adopted at close() and may resume after display_main's
// writer, and what its annotator captures, are gone (docs/gpu-video.md §9):
// after disable() returns, nothing they send reaches them.

#include <aa/display/TelemetryWriter.hpp>

#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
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
    // What arrived after disable().
    [[nodiscard]] std::size_t refused() const {
        const std::lock_guard lock{mutex_};
        return refused_;
    }

private:
    mutable std::mutex mutex_;
    TelemetryWriter* writer_;
    std::size_t refused_{};
};

// Ends the zero-copy producers after the display's teardown: waits `budget` for
// retired decode owners, then disables their endpoint. True when the run needs
// a process restart (an owner still running, or the path already requires
// one): the log then says so and gets no completion record. `State` is
// consumer::gpu::GpuPathState.
template<class State>
[[nodiscard]] bool settle_decoder_owners(State& state, ProducerEndpoint& producers, TelemetryWriter& telemetry,
                                         std::chrono::milliseconds budget) {
    const std::size_t running = state.join_retired(budget);
    const bool restart = running != 0 || state.restart_required();
    if (restart) {
        telemetry.set_completion_record({});
        static_cast<void>(telemetry.enqueue(
            "{\"event\":\"display_error\",\"stage\":\"shutdown\",\"code\":\"restart_required\",\"cause\":\""
            + std::string{running != 0 ? "decoder_owner_outstanding" : "gpu_path_restart_required"}
            + "\",\"decoder_owners\":" + std::to_string(running) + "}"));
    }
    producers.disable();
    return restart;
}

} // namespace aa::display
